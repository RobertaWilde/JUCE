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

//==============================================================================
template <typename SampleType>
void Limiter<SampleType>::setThreshold (SampleType newThreshold)
{
    thresholddB = newThreshold;
    update();
}

template <typename SampleType>
void Limiter<SampleType>::setRelease (SampleType newRelease)
{
    releaseTime = newRelease;
    update();
}

//==============================================================================
template <typename SampleType>
void Limiter<SampleType>::prepare (const ProcessSpec& spec)
{
    jassert (spec.sampleRate > 0);
    jassert (spec.numChannels > 0);

    sampleRate = spec.sampleRate;

    update();
    reset();
}

template <typename SampleType>
void Limiter<SampleType>::reset()
{
    reductionDb = SampleType (0);
    holdRemaining = 0;
}

//==============================================================================
template <typename SampleType>
void Limiter<SampleType>::update()
{
    // Make-up gain brings the threshold level up to just below full scale so the
    // limiter behaves like a ceiling limiter without ever needing a hard clipper.
    makeupGain = Decibels::decibelsToGain (-thresholddB, (SampleType) -100.0);

    holdSamples = jmax (1, roundToInt (sampleRate * holdTimeMs / 1000.0));

    // One-pole coefficient for an exponential release of the requested duration.
    const auto safeRelease = jmax (releaseTime, SampleType (0.1));
    releaseCoeff = SampleType (1)
                   - SampleType (std::exp (SampleType (-1000.0) / (safeRelease * SampleType (sampleRate))));
}

//==============================================================================
template class Limiter<float>;
template class Limiter<double>;

} // namespace juce::dsp
