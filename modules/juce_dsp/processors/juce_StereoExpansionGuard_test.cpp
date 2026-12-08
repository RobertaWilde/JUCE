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

namespace
{
constexpr int guardTestBlockSize = 128;
constexpr float guardTestTwoPi = 6.2831853071795864769f;

float guardTestTone (int sampleIndex, int cyclesPerBlock, float amplitude) noexcept
{
    return amplitude * std::sin (guardTestTwoPi * static_cast<float> (cyclesPerBlock)
                                 * static_cast<float> (sampleIndex)
                                 / static_cast<float> (guardTestBlockSize));
}

/** Injecting renderer that flips the right channel after the widening matrix,
    creating a real mono-fold cancellation that the fold guard must catch. */
struct FaultyStereoExpansionGuard final : StereoExpansionGuard<float>
{
    void renderWideBlock (const float* leftIn, const float* rightIn,
                          float* leftOut, float* rightOut,
                          std::size_t numSamples, double sideBoost) noexcept override
    {
        StereoExpansionGuard<float>::renderWideBlock (leftIn, rightIn, leftOut, rightOut,
                                                      numSamples, sideBoost);

        for (std::size_t i = 0; i < numSamples; ++i)
            rightOut[i] = -rightOut[i];
    }
};
} // namespace

class StereoExpansionGuardTest final : public UnitTest
{
public:
    StereoExpansionGuardTest()
        : UnitTest ("StereoExpansionGuard", "DSP")
    {
    }

    void runTest() override
    {
        testCase ("fully inverted phase block is detected and bypassed", [&]
        {
            std::vector<float> left (guardTestBlockSize), right (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize, 0.0f), outRight (guardTestBlockSize, 0.0f);

            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                left[i] = guardTestTone (i, 3, 0.5f);
                right[i] = -left[i]; // perfect anti-phase
            }

            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (1.0f);

            const auto pre = guard.evaluateBlock (left.data(), right.data(), guardTestBlockSize);
            expect (pre.risk == StereoExpansionGuard<float>::Risk::critical);
            expect (StereoExpansionGuard<float>::hasFlag (pre.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::phaseInverted));
            expectWithinAbsoluteError (pre.correlation, -1.0, 1.0e-4);
            expectWithinAbsoluteError (pre.appliedExpansion, 0.0, 1.0e-12);

            const auto record = guard.processBlock (left.data(), right.data(),
                                                    outLeft.data(), outRight.data(),
                                                    guardTestBlockSize);

            expectWithinAbsoluteError (record.correlation, -1.0, 1.0e-4);
            expect (record.risk == StereoExpansionGuard<float>::Risk::critical);
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::phaseInverted));
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::deliveredDry));
            expectWithinAbsoluteError (record.appliedExpansion, 0.0, 1.0e-12);
            expect (record.foldLossDb >= 60.0); // perfect mono cancellation is capped high

            bool outputMatchesInput = true;
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                outputMatchesInput = outputMatchesInput && outLeft[i] == left[i]
                                                     && outRight[i] == right[i];
            }
            expect (outputMatchesInput, "inverted block must pass through untouched");

            const auto stats = guard.getStatistics();
            expectEquals (stats.blocksProcessed, static_cast<std::uint64_t> (1));
            expectEquals (stats.criticalBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.phaseInvertedBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.dryBlocks, static_cast<std::uint64_t> (1));
        });

        testCase ("mono input is flagged and stays mono-safe", [&]
        {
            std::vector<float> mono (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize, 0.0f), outRight (guardTestBlockSize, 0.0f);

            for (int i = 0; i < guardTestBlockSize; ++i)
                mono[i] = guardTestTone (i, 4, 0.4f);

            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (0.8f);

            const auto record = guard.processBlock (mono.data(), mono.data(),
                                                    outLeft.data(), outRight.data(),
                                                    guardTestBlockSize);

            expectWithinAbsoluteError (record.correlation, 1.0, 1.0e-4);
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::monoInput));
            expect (record.risk == StereoExpansionGuard<float>::Risk::safe);
            expectWithinAbsoluteError (record.appliedExpansion, 0.8, 1.0e-6);
            expectWithinAbsoluteError (record.foldLossDb, 0.0, 0.01);
            expectWithinAbsoluteError (record.foldRegressionDb, 0.0, 0.01);

            bool outputMatchesMono = true;
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                outputMatchesMono = outputMatchesMono
                                  && std::abs (outLeft[i] - mono[i]) < 1.0e-6f
                                  && std::abs (outRight[i] - mono[i]) < 1.0e-6f;
            }
            expect (outputMatchesMono, "mono input must remain identical after widening");

            expectEquals (guard.getStatistics().monoInputBlocks,
                          static_cast<std::uint64_t> (1));
        });

        testCase ("zero expansion amount is a bit-exact bypass", [&]
        {
            std::vector<float> left (guardTestBlockSize), right (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize, 0.0f), outRight (guardTestBlockSize, 0.0f);

            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                left[i] = guardTestTone (i, 2, 0.4f);
                right[i] = 0.6f * left[i] + 0.4f * guardTestTone (i, 7, 0.4f);
            }

            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (0.0f);

            const auto record = guard.processBlock (left.data(), right.data(),
                                                    outLeft.data(), outRight.data(),
                                                    guardTestBlockSize);

            expectWithinAbsoluteError (record.requestedExpansion, 0.0, 1.0e-12);
            expectWithinAbsoluteError (record.appliedExpansion, 0.0, 1.0e-12);
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::expansionRequestedZero));
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::deliveredDry));
            expect (record.correlation > 0.0); // record still carries the measured correlation

            bool bitExact = true;
            for (int i = 0; i < guardTestBlockSize; ++i)
                bitExact = bitExact && outLeft[i] == left[i] && outRight[i] == right[i];
            expect (bitExact, "amount zero must copy the input exactly");

            expectEquals (guard.getStatistics().expansionZeroBlocks,
                          static_cast<std::uint64_t> (1));
        });

        testCase ("zero correlation is adaptively limited and fold-safe", [&]
        {
            std::vector<float> left (guardTestBlockSize), right (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize, 0.0f), outRight (guardTestBlockSize, 0.0f);

            // One full period of sine / cosine over the block: exact orthogonality.
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                const float angle = guardTestTwoPi * static_cast<float> (i)
                                   / static_cast<float> (guardTestBlockSize);
                left[i] = 0.5f * std::sin (angle);
                right[i] = 0.5f * std::cos (angle);
            }

            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (1.0f);

            const auto record = guard.processBlock (left.data(), right.data(),
                                                    outLeft.data(), outRight.data(),
                                                    guardTestBlockSize);

            expectWithinAbsoluteError (record.correlation, 0.0, 1.0e-4);
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::decorrelated));
            expect (record.risk == StereoExpansionGuard<float>::Risk::caution);
            expect (record.appliedExpansion > 0.0 && record.appliedExpansion < 1.0,
                    "zero-correlation block must receive a reduced but non-zero expansion");
            expect (record.foldLossDb <= guard.getConfig().foldLossLimitDb + 1.0e-6);
            expectWithinAbsoluteError (record.foldRegressionDb, 0.0, 0.01);

            // The M/S matrix preserves the mono fold exactly.
            double inputMonoSquare = 0.0, outputMonoSquare = 0.0;
            double inputSideSquare = 0.0, outputSideSquare = 0.0;
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                const double inMono = 0.5 * (left[i] + right[i]);
                const double outMono = 0.5 * (outLeft[i] + outRight[i]);
                inputMonoSquare += inMono * inMono;
                outputMonoSquare += outMono * outMono;
                const double inSide = 0.5 * (left[i] - right[i]);
                const double outSide = 0.5 * (outLeft[i] - outRight[i]);
                inputSideSquare += inSide * inSide;
                outputSideSquare += outSide * outSide;
            }
            expectWithinAbsoluteError (std::sqrt (outputMonoSquare), std::sqrt (inputMonoSquare), 1.0e-5);
            const double sideGain = std::sqrt (outputSideSquare / inputSideSquare);
            const double expectedBoost = 1.0 + record.appliedExpansion
                                             * (guard.getConfig().maxSideBoost - 1.0);
            expectWithinAbsoluteError (sideGain, expectedBoost, 2.0e-3);
            expect (outputSideSquare > inputSideSquare * 1.2, "side channel is actually widened");
        });

        testCase ("block records and risk statistics are accumulated", [&]
        {
            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (1.0f);

            std::vector<float> l (guardTestBlockSize), r (guardTestBlockSize);
            std::vector<float> ol (guardTestBlockSize), or_ (guardTestBlockSize);

            // Block 1: fully inverted, amount 1.
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                l[i] = guardTestTone (i, 3, 0.5f);
                r[i] = -l[i];
            }
            guard.processBlock (l.data(), r.data(), ol.data(), or_.data(), guardTestBlockSize);

            // Block 2: mono input, amount 0.8.
            guard.setExpansionAmount (0.8f);
            for (int i = 0; i < guardTestBlockSize; ++i)
                l[i] = r[i] = guardTestTone (i, 4, 0.4f);
            guard.processBlock (l.data(), r.data(), ol.data(), or_.data(), guardTestBlockSize);

            // Block 3: zero correlation but amount 0.
            guard.setExpansionAmount (0.0f);
            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                const float angle = guardTestTwoPi * static_cast<float> (i)
                                   / static_cast<float> (guardTestBlockSize);
                l[i] = 0.5f * std::sin (angle);
                r[i] = 0.5f * std::cos (angle);
            }
            guard.processBlock (l.data(), r.data(), ol.data(), or_.data(), guardTestBlockSize);

            // Block 4: zero correlation with full request.
            guard.setExpansionAmount (1.0f);
            guard.processBlock (l.data(), r.data(), ol.data(), or_.data(), guardTestBlockSize);

            const auto stats = guard.getStatistics();
            expectEquals (stats.blocksProcessed, static_cast<std::uint64_t> (4));
            expectEquals (stats.criticalBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.monoInputBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.expansionZeroBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.phaseInvertedBlocks, static_cast<std::uint64_t> (1));
            expectEquals (stats.decorrelatedBlocks, static_cast<std::uint64_t> (2));
            expectEquals (stats.dryBlocks, static_cast<std::uint64_t> (2));
            expectEquals (stats.clampBlocks, static_cast<std::uint64_t> (2));
            expect (stats.correlationMin <= -0.99);
            expect (stats.correlationMax >= 0.99);
            expect (stats.averageCorrelation() < 0.25 && stats.averageCorrelation() > -0.25);

            const auto records = guard.getRecords();
            expectEquals (static_cast<int> (records.size()), 4);
            for (std::size_t i = 0; i < records.size(); ++i)
            {
                expectEquals (records[i].blockIndex, static_cast<std::uint64_t> (i + 1));
                expect (records[i].correlation >= -1.0 && records[i].correlation <= 1.0);
                expect (records[i].requestedExpansion >= 0.0 && records[i].requestedExpansion <= 1.0);
                expect (records[i].appliedExpansion >= 0.0 && records[i].appliedExpansion <= 1.0);
                expect (records[i].foldLossDb >= 0.0);
            }

            guard.clearStatistics();
            guard.clearHistory();
            expectEquals (guard.getStatistics().blocksProcessed, static_cast<std::uint64_t> (0));
            expectEquals (static_cast<int> (guard.getRecords().size()), 0);
        });

        testCase ("fold verification rolls back a cancellation-causing render", [&]
        {
            FaultyStereoExpansionGuard guard;
            guard.setExpansionAmount (1.0f);

            std::vector<float> left (guardTestBlockSize), right (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize, 0.0f), outRight (guardTestBlockSize, 0.0f);

            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                const float x = guardTestTone (i, 3, 0.5f);
                left[i] = x;
                right[i] = 0.9f * x; // strongly correlated, so the wide render is active
            }

            const auto record = guard.processBlock (left.data(), right.data(),
                                                    outLeft.data(), outRight.data(),
                                                    guardTestBlockSize);

            expect (record.foldGuardRolledBack);
            expect (StereoExpansionGuard<float>::hasFlag (record.flags,
                                                          StereoExpansionGuard<float>::BlockFlag::foldGuardTripped));
            expectEquals (guard.getStatistics().foldGuardTrippedBlocks,
                          static_cast<std::uint64_t> (1));

            bool restored = true;
            for (int i = 0; i < guardTestBlockSize; ++i)
                restored = restored && outLeft[i] == left[i] && outRight[i] == right[i];
            expect (restored, "rollback must restore the dry input buffers");
        });

        testCase ("JUCE AudioBlock and ProcessContext integration", [&]
        {
            AudioBuffer<float> buffer (2, guardTestBlockSize);

            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                buffer.setSample (0, i, guardTestTone (i, 3, 0.4f));
                buffer.setSample (1, i, guardTestTone (i, 6, 0.4f));
            }

            StereoExpansionGuard<float> guard;
            guard.prepare (ProcessSpec { 48000.0, static_cast<std::uint32_t> (guardTestBlockSize), 2u });
            guard.setExpansionAmount (0.5f);

            AudioBlock<float> block (buffer);
            const auto first = guard.process (block);
            expectEquals (first.blockIndex, static_cast<std::uint64_t> (1));
            expect (first.appliedExpansion > 0.0);

            ProcessContextReplacing<float> context (block);
            guard.process (context);
            expectEquals (guard.getLastRecord().blockIndex, static_cast<std::uint64_t> (2));
        });

        testCase ("128-sample block stays within the 0.1 ms budget", [&]
        {
            StereoExpansionGuard<float> guard;
            guard.setExpansionAmount (1.0f);

            std::vector<float> left (guardTestBlockSize), right (guardTestBlockSize);
            std::vector<float> outLeft (guardTestBlockSize), outRight (guardTestBlockSize);

            for (int i = 0; i < guardTestBlockSize; ++i)
            {
                left[i] = guardTestTone (i, 3, 0.5f);
                right[i] = guardTestTone (i, 5, 0.4f);
            }

            const int warmupBlocks = 500;
            const int timedBlocks = 5000;

            for (int i = 0; i < warmupBlocks; ++i)
                guard.processBlock (left.data(), right.data(), outLeft.data(), outRight.data(),
                                    guardTestBlockSize);

            const double startMs = Time::getMillisecondCounterHiRes();
            for (int i = 0; i < timedBlocks; ++i)
                guard.processBlock (left.data(), right.data(), outLeft.data(), outRight.data(),
                                    guardTestBlockSize);
            const double elapsedMs = Time::getMillisecondCounterHiRes() - startMs;
            const double millisecondsPerBlock = elapsedMs / static_cast<double> (timedBlocks);

            logMessage ("StereoExpansionGuard performance: "
                        + String (millisecondsPerBlock * 1.0e3, 3) + " us per 128-sample block");

            expect (millisecondsPerBlock < 0.1,
                    "a 128-sample block must process in under 0.1 ms");
        });
    }
};

static StereoExpansionGuardTest stereoExpansionGuardUnitTest;

} // namespace juce::dsp
