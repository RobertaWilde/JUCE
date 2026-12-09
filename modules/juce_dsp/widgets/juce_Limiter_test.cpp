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

class LimiterTest final : public UnitTest
{
public:
    LimiterTest()
        : UnitTest ("Limiter", UnitTestCategories::dsp) {}

    void runTest() override
    {
        constexpr double sampleRate = 48000.0;
        constexpr int blockSize = 256;

        auto processReplacing = [] (Limiter<float>& limiter, AudioBuffer<float>& buffer)
        {
            for (int startSample = 0; startSample < buffer.getNumSamples(); startSample += blockSize)
            {
                auto block = AudioBlock<float> (buffer)
                                 .getSubBlock ((size_t) startSample, (size_t) blockSize);
                ProcessContextReplacing<float> context (block);
                limiter.process (context);
            }
        };

        beginTest ("Extreme inputs never exceed full scale");
        {
            for (auto threshold : { -20.0f, -10.0f, -1.0f })
            {
                Limiter<float> limiter;
                limiter.prepare ({ sampleRate, 2, (uint32) blockSize });
                limiter.setThreshold (threshold);
                limiter.setRelease (100.0f);

                const int numSamples = (int) sampleRate / blockSize * blockSize;
                AudioBuffer<float> buffer (2, numSamples);

                // Full-scale square wave, full-scale impulses and a very hot tone,
                // all well above any sensible threshold.
                for (int i = 0; i < numSamples; ++i)
                {
                    const auto impulse = (i % 97 == 0 ? 8.0f : 0.0f);
                    const auto square  = (i % 2 == 0 ? 4.0f : -4.0f);
                    const auto tone    = 6.0f * std::sin (i * 0.13f);
                    const auto value   = square + impulse + tone;

                    buffer.setSample (0, i, value);
                    buffer.setSample (1, i, -value * 0.5f);
                }

                processReplacing (limiter, buffer);

                float maximum = 0.0f;
                for (int c = 0; c < buffer.getNumChannels(); ++c)
                    for (int i = 0; i < numSamples; ++i)
                        maximum = jmax (maximum, std::abs (buffer.getSample (c, i)));

                expect (maximum <= 1.0f, "Limiter output clipped the ceiling");
            }
        }

        beginTest ("Signals below the threshold receive only make-up gain");
        {
            Limiter<float> limiter;
            limiter.prepare ({ sampleRate, 1, (uint32) blockSize });
            limiter.setThreshold (-6.0f);
            limiter.setRelease (50.0f);
            const auto makeupGain = Decibels::decibelsToGain (6.0f);

            const int numSamples = blockSize * 4;
            AudioBuffer<float> buffer (1, numSamples);

            for (int i = 0; i < numSamples; ++i)
                buffer.setSample (0, i, 0.1f * std::sin (i * 0.07f));

            const auto original = AudioBuffer<float> (buffer);
            processReplacing (limiter, buffer);

            for (int i = 0; i < numSamples; ++i)
            {
                expectWithinAbsoluteError (buffer.getSample (0, i),
                                            original.getSample (0, i) * makeupGain,
                                            1.0e-5f);
                expect (std::abs (buffer.getSample (0, i)) <= 1.0f);
            }
        }

        beginTest ("All channels share the same gain (stereo linking)");
        {
            Limiter<float> limiter;
            limiter.prepare ({ sampleRate, 2, (uint32) blockSize });
            limiter.setThreshold (-12.0f);
            limiter.setRelease (100.0f);

            const int numSamples = blockSize * 8;
            AudioBuffer<float> input (2, numSamples), output (2, numSamples);

            for (int i = 0; i < numSamples; ++i)
            {
                input.setSample (0, i, 3.0f * ((i % 2) ? 1.0f : -1.0f));
                input.setSample (1, i, input.getSample (0, i) * 0.25f);
            }

            output = input;
            processReplacing (limiter, output);

            for (int i = 0; i < numSamples; ++i)
            {
                const auto leftInput  = input.getSample (0, i);
                const auto rightInput = input.getSample (1, i);

                if (std::abs (leftInput) > 1.0e-6f && std::abs (rightInput) > 1.0e-6f)
                {
                    const auto leftGain  = output.getSample (0, i) / leftInput;
                    const auto rightGain = output.getSample (1, i) / rightInput;
                    expectWithinAbsoluteError (leftGain, rightGain, 1.0e-5f);
                }
            }
        }

        beginTest ("Release recovers smoothly without pumping or overshoot");
        {
            Limiter<float> limiter;
            limiter.prepare ({ sampleRate, 1, (uint32) blockSize });
            limiter.setThreshold (-10.0f);
            limiter.setRelease (100.0f);

            const int numSamples = (int) sampleRate / blockSize * blockSize;
            const int loudEnd = numSamples / 2;
            AudioBuffer<float> buffer (1, numSamples);

            for (int i = 0; i < numSamples; ++i)
                buffer.setSample (0, i, i < loudEnd ? 2.0f * ((i % 2) ? 1.0f : -1.0f)
                                                     : 0.05f * std::sin (i * 0.02f));

            processReplacing (limiter, buffer);

            float maximum = 0.0f;
            for (int i = 0; i < numSamples; ++i)
                maximum = jmax (maximum, std::abs (buffer.getSample (0, i)));
            expect (maximum <= 1.0f, "Recovery overshot the ceiling");

            // During recovery the applied gain must never decrease again: a
            // monotonic recovery is what removes the pumping/breathing tail.
            float previousGain = 0.0f;
            for (int i = loudEnd; i < numSamples; ++i)
            {
                const auto inputValue = i < loudEnd ? 2.0f * ((i % 2) ? 1.0f : -1.0f)
                                                    : 0.05f * std::sin (i * 0.02f);
                const auto gain = std::abs (inputValue) > 1.0e-6f
                                      ? std::abs (buffer.getSample (0, i) / inputValue)
                                      : previousGain;

                expect (gain >= previousGain - 1.0e-5f, "Gain dipped during release");
                previousGain = jmax (previousGain, gain);
            }
        }

        beginTest ("Bypassed processing copies the input untouched");
        {
            Limiter<float> limiter;
            limiter.prepare ({ sampleRate, 1, (uint32) blockSize });
            limiter.setThreshold (-10.0f);

            AudioBuffer<float> input (1, blockSize), output (1, blockSize);
            for (int i = 0; i < blockSize; ++i)
                input.setSample (0, i, 2.0f * std::sin (i * 0.3f));

            output.clear();
            AudioBlock<float> inBlock (input), outBlock (output);
            ProcessContextNonReplacing<float> context (inBlock, outBlock);
            context.isBypassed = true;
            limiter.process (context);

            for (int i = 0; i < blockSize; ++i)
                expectEquals (output.getSample (0, i), input.getSample (0, i));
        }

        beginTest ("Reset clears the gain reduction state");
        {
            Limiter<float> limiter;
            limiter.prepare ({ sampleRate, 1, (uint32) blockSize });
            limiter.setThreshold (-10.0f);
            const auto makeupGain = Decibels::decibelsToGain (10.0f);

            AudioBuffer<float> loud (1, blockSize);
            for (int i = 0; i < blockSize; ++i)
                loud.setSample (0, i, 4.0f);

            processReplacing (limiter, loud);
            limiter.reset();

            AudioBuffer<float> quiet (1, blockSize);
            for (int i = 0; i < blockSize; ++i)
                quiet.setSample (0, i, 0.05f);

            const auto original = AudioBuffer<float> (quiet);
            processReplacing (limiter, quiet);

            for (int i = 0; i < blockSize; ++i)
                expectWithinAbsoluteError (quiet.getSample (0, i),
                                            original.getSample (0, i) * makeupGain,
                                            1.0e-5f);
        }
    }
};

static LimiterTest limiterUnitTest;

} // namespace juce::dsp
