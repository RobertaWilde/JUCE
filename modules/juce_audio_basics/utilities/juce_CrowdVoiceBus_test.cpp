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

#include <thread>

namespace juce
{
namespace
{

constexpr int crowdTestBlockSize = 128;

void fillCrowdTestSource (std::vector<float>& source, int sourceIndex, float amplitude)
{
    for (std::size_t sample = 0; sample < source.size(); ++sample)
    {
        const auto phase = 0.0031f * static_cast<float> (sample)
                         + 0.071f * static_cast<float> (sourceIndex);
        source[sample] = amplitude * std::sin (phase);
    }
}

float peakOf (const std::vector<float>& samples)
{
    float peak = 0.0f;

    for (const auto sample : samples)
        peak = std::max (peak, std::abs (sample));

    return peak;
}

double rmsDbOf (const std::vector<float>& samples)
{
    double energy = 0.0;

    for (const auto sample : samples)
        energy += static_cast<double> (sample) * static_cast<double> (sample);

    return energy > 0.0
         ? 10.0 * std::log10 (energy / static_cast<double> (samples.size()))
         : -std::numeric_limits<double>::infinity();
}

} // namespace

struct CrowdVoiceBusTests final : public UnitTest
{
    CrowdVoiceBusTests() : UnitTest ("CrowdVoiceBus", UnitTestCategories::audio) {}

    void runTest() override
    {
        beginTest ("200 sources stay inside the loudness and peak budgets");
        {
            CrowdVoiceBusOptions options;
            options.sampleRate = 48000.0;
            options.maxBlockSize = crowdTestBlockSize;
            options.loudnessBudgetDb = -18.0f;
            options.peakCeilingDb = -0.1f;

            CrowdVoiceBus bus (options);
            constexpr int numSources = 200;
            std::vector<std::vector<float>> sourceStorage (
                numSources, std::vector<float> (crowdTestBlockSize));
            std::array<const float*, CrowdVoiceBus::maxSources> sourceChannels {};

            for (int sourceIndex = 0; sourceIndex < numSources; ++sourceIndex)
            {
                fillCrowdTestSource (sourceStorage[static_cast<std::size_t> (sourceIndex)],
                                     sourceIndex, 0.5f);
                const auto sourceId = bus.addSource();
                expectEquals (sourceId, sourceIndex);
                sourceChannels[static_cast<std::size_t> (sourceId)] =
                    sourceStorage[static_cast<std::size_t> (sourceIndex)].data();
            }

            std::vector<float> output (crowdTestBlockSize);
            float* outputChannels[] = { output.data() };
            std::vector<float> allOutput;
            allOutput.reserve (static_cast<std::size_t> (crowdTestBlockSize * 100));
            float observedPeak = 0.0f;

            for (int block = 0; block < 100; ++block)
            {
                expect (bus.tryProcessBlock (sourceChannels.data(),
                                             numSources,
                                             outputChannels,
                                             1,
                                             crowdTestBlockSize));
                observedPeak = std::max (observedPeak, peakOf (output));
                allOutput.insert (allOutput.end(), output.begin(), output.end());
            }

            const auto report = bus.getLatestBlockReport();
            const auto statistics = bus.getStatistics();

            expectEquals (report.activeSources, numSources);
            expect (report.inputRmsDb > 0.0f);
            expect (report.outputRmsDb <= options.loudnessBudgetDb + 0.01f);
            expect (rmsDbOf (allOutput) <= options.loudnessBudgetDb + 0.01f);
            expect (observedPeak <= 1.0f);
            expectEquals (statistics.clippedSamples, static_cast<std::uint64_t> (0));
            expectEquals (statistics.budgetEngagedBlocks, static_cast<std::uint64_t> (100));
            expect (statistics.integratedOutputLoudnessDb <= options.loudnessBudgetDb + 0.01);
        }

        beginTest ("A quiet single source remains transparent");
        {
            CrowdVoiceBusOptions options;
            options.maxBlockSize = crowdTestBlockSize;
            options.loudnessBudgetDb = -12.0f;
            options.peakCeilingDb = -0.1f;

            CrowdVoiceBus bus (options);
            std::vector<float> source (crowdTestBlockSize, 0.1f);
            std::vector<float> output (crowdTestBlockSize);
            const auto sourceId = bus.addSource (CrowdSourceRole::ambience);
            const float* sourceChannels[] = { source.data() };
            float* outputChannels[] = { output.data() };

            expect (bus.tryProcessBlock (sourceChannels, 1, outputChannels, 1,
                                         crowdTestBlockSize));

            for (int sample = 0; sample < crowdTestBlockSize; ++sample)
                expectWithinAbsoluteError (output[static_cast<std::size_t> (sample)],
                                           0.1f, 1.0e-7f);

            expectEquals (bus.getLatestBlockReport().activeSources, 1);
            expectEquals (sourceId, 0);
            expect (! bus.getLatestBlockReport().loudnessBudgetEngaged);
        }

        beginTest ("Voice sources receive priority over ambience");
        {
            CrowdVoiceBusOptions options;
            options.maxBlockSize = crowdTestBlockSize;
            options.loudnessBudgetDb = 0.0f;
            options.peakCeilingDb = 0.0f;
            options.voicePriorityDb = 6.0f;
            options.ambienceDuckDb = 6.0f;
            options.sourceGainSmoothingMs = 0.0f;

            CrowdVoiceBus bus (options);
            std::vector<float> voice (crowdTestBlockSize, 0.1f);
            std::vector<float> ambience (crowdTestBlockSize, 0.1f);
            std::vector<float> output (crowdTestBlockSize);
            const auto voiceId = bus.addSource (CrowdSourceRole::voice);
            const auto ambienceId = bus.addSource (CrowdSourceRole::ambience);
            const float* sourceChannels[] = { voice.data(), ambience.data() };
            float* outputChannels[] = { output.data() };

            expect (bus.tryProcessBlock (sourceChannels, 2, outputChannels, 1,
                                         crowdTestBlockSize));

            const auto voiceGain = std::pow (10.0f, 6.0f * 0.05f);
            const auto ambienceGain = std::pow (10.0f, -6.0f * 0.05f);
            const auto expected = 0.1f * (voiceGain + ambienceGain);

            expectWithinAbsoluteError (output[0], expected, 1.0e-6f);
            expectEquals (bus.getLatestBlockReport().activeVoiceSources, 1);
            expect (bus.removeSource (voiceId));

            expect (bus.tryProcessBlock (sourceChannels, 2, outputChannels, 1,
                                         crowdTestBlockSize));
            expectWithinAbsoluteError (output.back(), 0.1f, 1.0e-6f);
            expectEquals (bus.getLatestBlockReport().activeVoiceSources, 0);
            expect (bus.isSourceActive (ambienceId));
        }

        beginTest ("The peak ceiling is independent of the RMS budget");
        {
            CrowdVoiceBusOptions options;
            options.maxBlockSize = crowdTestBlockSize;
            options.loudnessBudgetDb = 0.0f;
            options.peakCeilingDb = -0.1f;

            CrowdVoiceBus bus (options);
            std::vector<float> source (crowdTestBlockSize, 2.0f);
            std::vector<float> output (crowdTestBlockSize);
            bus.addSource();
            const float* sourceChannels[] = { source.data() };
            float* outputChannels[] = { output.data() };

            expect (bus.tryProcessBlock (sourceChannels, 1, outputChannels, 1,
                                         crowdTestBlockSize));

            const auto report = bus.getLatestBlockReport();
            const auto ceiling = Decibels::decibelsToGain (options.peakCeilingDb);
            expect (report.peakLimiterEngaged);
            expect (peakOf (output) <= ceiling + 1.0e-6f);
            expectEquals (bus.getStatistics().clippedSamples,
                          static_cast<std::uint64_t> (0));
        }

        beginTest ("Control updates are safe alongside the render callback");
        {
            CrowdVoiceBusOptions options;
            options.maxBlockSize = crowdTestBlockSize;

            CrowdVoiceBus bus (options);
            std::vector<float> source (crowdTestBlockSize, 0.2f);
            std::array<const float*, CrowdVoiceBus::maxSources> sourceChannels {};
            sourceChannels.fill (source.data());

            const auto stableId = bus.addSource();
            expectEquals (stableId, 0);
            std::vector<float> output (crowdTestBlockSize);
            float* outputChannels[] = { output.data() };

            std::atomic<bool> start { false };
            std::atomic<bool> stop { false };

            std::thread controlThread ([&]
            {
                int changingId = -1;

                while (! start.load (std::memory_order_acquire))
                    std::this_thread::yield();

                while (! stop.load (std::memory_order_acquire))
                {
                    if (changingId >= 0)
                    {
                        bus.setSourceRole (changingId, CrowdSourceRole::voice);
                        bus.setSourceGainDb (changingId, -3.0f);
                        bus.removeSource (changingId);
                        changingId = -1;
                    }
                    else
                    {
                        changingId = bus.addSource (CrowdSourceRole::ambience, -6.0f);
                    }
                }

                if (changingId >= 0)
                    bus.removeSource (changingId);
            });

            start.store (true, std::memory_order_release);

            for (int block = 0; block < 5000; ++block)
            {
                if (! bus.tryProcessBlock (sourceChannels.data(),
                                           CrowdVoiceBus::maxSources,
                                           outputChannels,
                                           1,
                                           crowdTestBlockSize))
                {
                    --block;
                    std::this_thread::yield();
                }
            }

            stop.store (true, std::memory_order_release);
            controlThread.join();

            const auto statistics = bus.getStatistics();
            expectEquals (statistics.renderedSamples,
                          static_cast<std::uint64_t> (5000 * crowdTestBlockSize));
            expectEquals (statistics.clippedSamples, static_cast<std::uint64_t> (0));

            bus.removeSource (stableId);
            expectEquals (bus.getActiveSourceCount(), 0);
            expectEquals (bus.getRenderedSampleCount(),
                          static_cast<std::uint64_t> (5000 * crowdTestBlockSize));
        }

        beginTest ("Concurrent render callbacks cannot enter the DSP state together");
        {
            CrowdVoiceBusOptions options;
            options.maxBlockSize = crowdTestBlockSize;
            CrowdVoiceBus bus (options);
            std::vector<float> source (crowdTestBlockSize, 0.3f);
            const float* sourceChannels[] = { source.data() };
            bus.addSource();

            constexpr int attemptsPerThread = 10000;
            std::atomic<bool> start { false };
            std::array<std::vector<float>, 2> outputs {
                std::vector<float> (crowdTestBlockSize),
                std::vector<float> (crowdTestBlockSize)
            };

            auto render = [&] (int index)
            {
                float* outputChannels[] = { outputs[static_cast<std::size_t> (index)].data() };

                while (! start.load (std::memory_order_acquire))
                    std::this_thread::yield();

                for (int attempt = 0; attempt < attemptsPerThread; ++attempt)
                    (void) bus.tryProcessBlock (sourceChannels, 1, outputChannels, 1,
                                                crowdTestBlockSize);
            };

            std::thread first (render, 0);
            std::thread second (render, 1);
            start.store (true, std::memory_order_release);
            first.join();
            second.join();

            const auto statistics = bus.getStatistics();
            expectEquals (statistics.blocksProcessed + statistics.rejectedConcurrentBlocks,
                          static_cast<std::uint64_t> (2 * attemptsPerThread));
            expectEquals (statistics.renderedSamples,
                          statistics.blocksProcessed
                              * static_cast<std::uint64_t> (crowdTestBlockSize));
            expectEquals (statistics.clippedSamples, static_cast<std::uint64_t> (0));
            expect (peakOf (outputs[0]) <= 1.0f);
            expect (peakOf (outputs[1]) <= 1.0f);
        }

        beginTest ("Two hours of playback has an exact sample clock");
        {
            constexpr double sampleRate = 48000.0;
            constexpr int blockSize = 48000;
            constexpr std::uint64_t expectedSamples = 345600000;

            CrowdVoiceBusOptions options;
            options.sampleRate = sampleRate;
            options.maxBlockSize = blockSize;
            options.loudnessBudgetEnabled = false;

            CrowdVoiceBus bus (options);
            std::vector<float> output (blockSize);
            float* outputChannels[] = { output.data() };
            const auto numBlocks = expectedSamples / static_cast<std::uint64_t> (blockSize);

            for (std::uint64_t block = 0; block < numBlocks; ++block)
                expect (bus.tryProcessBlock (nullptr, 0, outputChannels, 1, blockSize));

            expectEquals (bus.getRenderedSampleCount(), expectedSamples);
            expectEquals (bus.getBlockCount(), numBlocks);
            expectWithinAbsoluteError (bus.getRenderedTimeSeconds(), 7200.0, 1.0e-9);
            expectEquals (bus.getLatestBlockReport().renderedSamples, expectedSamples);
        }

        beginTest ("Sample-rate changes preserve sources and reset the clock");
        {
            CrowdVoiceBusOptions options;
            options.sampleRate = 44100.0;
            options.maxBlockSize = crowdTestBlockSize;

            CrowdVoiceBus bus (options);
            std::vector<float> source (crowdTestBlockSize, 1.5f);
            std::vector<float> output (crowdTestBlockSize);
            const float* sourceChannels[] = { source.data() };
            float* outputChannels[] = { output.data() };

            bus.addSource (CrowdSourceRole::voice);
            bus.addSource (CrowdSourceRole::ambience);
            expect (bus.tryProcessBlock (sourceChannels, 2, outputChannels, 1,
                                         crowdTestBlockSize));
            expect (bus.getRenderedSampleCount() > 0);

            options.sampleRate = 96000.0;
            bus.prepare (options);

            expectEquals (bus.getRenderedSampleCount(), static_cast<std::uint64_t> (0));
            expectEquals (bus.getActiveSourceCount(), 2);
            expectWithinAbsoluteError (bus.getSampleRate(), 96000.0, 0.0);
            expect (bus.tryProcessBlock (sourceChannels, 2, outputChannels, 1,
                                         crowdTestBlockSize));
            expect (peakOf (output) <= 1.0f);
            expectEquals (bus.getStatistics().clippedSamples,
                          static_cast<std::uint64_t> (0));
        }
    }
};

static CrowdVoiceBusTests crowdVoiceBusTests;

} // namespace juce
