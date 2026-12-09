/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-9-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

namespace juce::dsp
{

/**
    A look-ahead-free brick-wall limiter with standard threshold and release time
    controls.

    The limiter uses a single gain reduction envelope driven by the linked peak
    level of every channel, so stereo (or multichannel) material is processed with
    one common gain and cannot wander across the stereo image.

    The envelope is computed and smoothed entirely in the log (decibel) domain:
    attenuation reacts with a fast, one-sample attack whenever the signal exceeds
    the threshold, while recovery uses a short hold time followed by a single
    exponential release whose time constant matches the requested release time.
    Because the hold bridges short gaps between peaks and the log-domain release
    is smooth at every depth, the gain returns evenly to unity once the loud
    section ends, avoiding the audible "breathing" tail and pumping produced by
    cascaded, independently timed compressors.

    The output gain is hard bounded per sample against an internal ceiling below
    full scale, so even extreme input levels (e.g. a full-scale square wave or
    impulses) can never clip or wrap: the limiter attenuates instead of clipping.
    There is deliberately no hard sample clipper in the signal path.

    @tags{DSP}
*/
template <typename SampleType>
class Limiter
{
public:
    //==============================================================================
    /** Constructor. */
    Limiter() = default;

    //==============================================================================
    /** Sets the threshold in dB of the limiter.*/
    void setThreshold (SampleType newThreshold);

    /** Sets the release time in milliseconds of the limiter.*/
    void setRelease (SampleType newRelease);

    //==============================================================================
    /** Initialises the processor. */
    void prepare (const ProcessSpec& spec);

    /** Resets the internal state variables of the processor. */
    void reset();

    //==============================================================================
    /** Processes the input and output samples supplied in the processing context. */
    template <typename ProcessContext>
    void process (const ProcessContext& context) noexcept
    {
        const auto& inputBlock = context.getInputBlock();
        auto& outputBlock      = context.getOutputBlock();
        const auto numChannels = outputBlock.getNumChannels();
        const auto numSamples  = outputBlock.getNumSamples();

        jassert (inputBlock.getNumChannels() == numChannels);
        jassert (inputBlock.getNumSamples()  == numSamples);

        if (context.isBypassed)
        {
            outputBlock.copyFrom (inputBlock);
            return;
        }

        for (size_t i = 0; i < numSamples; ++i)
        {
            SampleType inputPeak = SampleType (0);

            for (size_t channel = 0; channel < numChannels; ++channel)
                inputPeak = jmax (inputPeak, std::abs (inputBlock.getChannelPointer (channel)[i]));

            const auto appliedGain = processGain (inputPeak);

            for (size_t channel = 0; channel < numChannels; ++channel)
            {
                auto* outputSamples = outputBlock.getChannelPointer (channel);
                outputSamples[i] = inputBlock.getChannelPointer (channel)[i] * appliedGain;
            }
        }
    }

private:
    //==============================================================================
    void update();

    /** Updates the gain reduction envelope for one linked peak value and returns
        the gain (including make-up gain) to apply to the current sample.
    */
    SampleType processGain (SampleType inputPeak) noexcept
    {
        const auto inputLevelDb = Decibels::gainToDecibels (inputPeak, (SampleType) -200.0);

        // Reduction needed to keep the signal at the threshold after make-up gain.
        const auto targetReductionDb = jmax (SampleType (0), inputLevelDb - thresholddB);

        if (targetReductionDb >= reductionDb)
        {
            // Attack: pull the gain down immediately so no peak can overshoot.
            reductionDb = targetReductionDb;
            holdRemaining = holdSamples;
        }
        else if (holdRemaining > 0)
        {
            // Hold the reduction briefly so short dips between peaks do not make
            // the gain pump up and down.
            --holdRemaining;
        }
        else
        {
            // Release: a single one-pole in the log (dB) domain. Recovery is
            // exponential and therefore smooth at every depth, with a time
            // constant equal to the user release time rather than an
            // artificially stretched tail that would be heard as "breathing".
            reductionDb += (targetReductionDb - reductionDb) * releaseCoeff;

            if (reductionDb < SampleType (1.0e-5))
                reductionDb = SampleType (0);
        }

        auto gain = makeupGain * Decibels::decibelsToGain (-reductionDb, (SampleType) -200.0);

        // Brick-wall safety bound: guarantee the ceiling regardless of attack
        // timing or numerical error. This attenuates instead of clipping.
        if (inputPeak > SampleType (0))
            gain = jmin (gain, ceiling / inputPeak);

        return gain;
    }

    //==============================================================================
    double sampleRate = 44100.0;
    SampleType thresholddB = -10.0, releaseTime = 100.0;

    SampleType makeupGain = SampleType (1);
    SampleType releaseCoeff = SampleType (0);
    SampleType reductionDb = SampleType (0);

    const SampleType ceiling = SampleType (0.999);
    const SampleType holdTimeMs = SampleType (5.0);

    int holdSamples = 0;
    int holdRemaining = 0;
};

} // namespace juce::dsp
