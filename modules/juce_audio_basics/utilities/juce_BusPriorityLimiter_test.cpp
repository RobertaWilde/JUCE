namespace juce
{
namespace
{

void fillConstant (AudioBuffer<float>& buffer, float value)
{
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        FloatVectorOperations::fill (buffer.getWritePointer (channel), value, buffer.getNumSamples());
}

float bufferPeakMagnitude (const AudioBuffer<float>& buffer)
{
    float peak = 0.0f;

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        peak = jmax (peak, buffer.getMagnitude (channel, 0, buffer.getNumSamples()));

    return peak;
}

BusPriorityLimiterOptions makeBoundaryOptions (double sampleRate, float lookaheadMs, float ceilingDb = 0.0f)
{
    BusPriorityLimiterOptions options;
    options.sampleRate = sampleRate;
    options.maxBlockSize = 128;
    options.ceilingDb = ceilingDb;
    options.lookaheadMs = lookaheadMs;
    options.peakHoldMs = 0.0f;
    return options;
}

} // namespace

struct BusPriorityLimiterTests final : public UnitTest
{
    BusPriorityLimiterTests() : UnitTest ("BusPriorityMixLimiter", UnitTestCategories::audio) {}

    void runTest() override
    {
        beginTest ("Bus table is refreshed on every mix block");
        {
            BusPriorityMixLimiter limiter (makeBoundaryOptions (48000.0, 0.0f));
            std::vector<int> busIds;
            busIds.reserve (64);

            for (int channel = 0; channel < 64; ++channel)
                busIds.push_back (limiter.addBus (channel % 4, channel % 3, 0.0f, { channel }));

            AudioBuffer<float> input (64, 128);
            AudioBuffer<float> output (2, 128);
            fillConstant (input, 1.0f);
            output.clear();

            limiter.processBlock (input, output);

            const auto& table = limiter.getBusTable();
            const auto& stats = limiter.getStatistics();

            expectEquals (static_cast<int> (table.size()), 64);
            expectEquals (stats.blocksProcessed, static_cast<std::uint64_t> (1));
            expect (stats.overloadBlocks == 1);
            expect (stats.maximumInputPeak > 1.0f);
            expect (bufferPeakMagnitude (output) <= 1.0f + 1.0e-5f);

            for (int index = 0; index < 64; ++index)
            {
                const auto& row = table[static_cast<size_t> (index)];
                expectEquals (row.busId, busIds[static_cast<size_t> (index)]);
                expectEquals (row.groupId, index % 4);
                expectEquals (row.priority, index % 3);
                expectWithinAbsoluteError (row.linearGain, 1.0f, 1.0e-6f);
                expectWithinAbsoluteError (row.limiter.sourcePeak, 1.0f, 1.0e-6f);
                expect (row.limiter.inputPeak > 0.999f);
                expect (row.limiter.totalGain > 0.0f);
                expect (row.limiter.outputPeak <= 1.0f + 1.0e-5f);
                expect (row.limiter.heldPeak >= 0.0f);
            }

            expect (limiter.setBusGainDb (busIds[0], -6.0f));
            limiter.processBlock (input, output);

            expectEquals (limiter.getStatistics().blocksProcessed, static_cast<std::uint64_t> (2));
            expectWithinAbsoluteError (table[0].gainDb, -6.0f, 1.0e-6f);
            expectWithinAbsoluteError (table[0].linearGain, Decibels::decibelsToGain (-6.0f), 1.0e-6f);
            expect (table[0].limiter.totalGain < table[1].limiter.totalGain);
        }

        beginTest ("All 64 full-scale channels stay below the ceiling with lookahead");
        {
            auto options = makeBoundaryOptions (48000.0, 5.0f, -0.1f);
            options.peakHoldMs = 1000.0f;
            BusPriorityMixLimiter limiter (options);

            for (int channel = 0; channel < 64; ++channel)
                limiter.addBus (channel % 8, 0, 0.0f, { channel });

            AudioBuffer<float> input (64, 128);
            AudioBuffer<float> output (2, 128);
            fillConstant (input, 1.0f);

            const float ceiling = Decibels::decibelsToGain (-0.1f);
            float observedOutputPeak = 0.0f;

            for (int block = 0; block < 32; ++block)
            {
                limiter.processBlock (input, output);
                observedOutputPeak = jmax (observedOutputPeak, bufferPeakMagnitude (output));
            }

            const auto& stats = limiter.getStatistics();
            expect (observedOutputPeak <= ceiling + 1.0e-5f);
            expect (observedOutputPeak > ceiling - 1.0e-5f);
            expectEquals (stats.overloadBlocks, static_cast<std::uint64_t> (32));
            expectEquals (stats.clippedSamples, static_cast<std::uint64_t> (32 * 128));
            expectWithinAbsoluteError (stats.maximumInputPeak, 64.0f, 1.0e-5f);
            expect (stats.peakHold > ceiling - 1.0e-4f);
            expect (stats.maximumGainReductionDb > 35.0f);

            for (const auto& row : limiter.getBusTable())
            {
                expect (row.limiter.heldPeak > 0.01f);
                expect (row.limiter.heldPeak <= ceiling + 1.0e-5f);
                expect (row.limiter.gainReductionDb > 35.0f);
            }
        }

        beginTest ("One muted bus contributes zero and a lone muted bus is silent");
        {
            BusPriorityMixLimiter limiter (makeBoundaryOptions (48000.0, 0.0f, 0.0f));
            std::vector<int> busIds;
            busIds.reserve (64);

            for (int channel = 0; channel < 64; ++channel)
                busIds.push_back (limiter.addBus (0, 0, 0.0f, { channel }));

            const int mutedIndex = 42;
            expect (limiter.setBusMuted (busIds[static_cast<size_t> (mutedIndex)], true));

            AudioBuffer<float> input (64, 128);
            AudioBuffer<float> output (2, 128);
            fillConstant (input, 1.0f);

            for (int block = 0; block < 4; ++block)
                limiter.processBlock (input, output);

            const auto& mutedRow = limiter.getBusTable()[static_cast<size_t> (mutedIndex)];
            expect (mutedRow.muted);
            expectWithinAbsoluteError (mutedRow.limiter.priorityGain, 0.0f, 0.0f);
            expectWithinAbsoluteError (mutedRow.limiter.totalGain, 0.0f, 0.0f);
            expectWithinAbsoluteError (mutedRow.limiter.outputPeak, 0.0f, 0.0f);
            expectWithinAbsoluteError (mutedRow.limiter.heldPeak, 0.0f, 0.0f);

            expect (bufferPeakMagnitude (output) <= 1.0f + 1.0e-6f);
            expectWithinAbsoluteError (output.getReadPointer (0)[0], 1.0f, 1.0e-5f);
            expectEquals (limiter.getStatistics().overloadBlocks, static_cast<std::uint64_t> (4));
            expectWithinAbsoluteError (limiter.getStatistics().maximumInputPeak, 63.0f, 1.0e-5f);

            BusPriorityMixLimiter solo (makeBoundaryOptions (48000.0, 0.0f, 0.0f));
            const int soloBus = solo.addBus (0, 0, 0.0f, { 0 });
            solo.setBusMuted (soloBus, true);

            AudioBuffer<float> soloInput (1, 128);
            AudioBuffer<float> soloOutput (2, 128);
            fillConstant (soloInput, 1.0f);

            solo.processBlock (soloInput, soloOutput);

            expect (bufferPeakMagnitude (soloOutput) == 0.0f);
            expectEquals (solo.getStatistics().blocksProcessed, static_cast<std::uint64_t> (1));
            expectEquals (solo.getStatistics().overloadBlocks, static_cast<std::uint64_t> (0));
            expectWithinAbsoluteError (solo.getStatistics().maximumInputPeak, 0.0f, 0.0f);
            expectWithinAbsoluteError (solo.getBusTable()[0].limiter.heldPeak, 0.0f, 0.0f);
        }

        beginTest ("Zero lookahead has no latency and limits the current block");
        {
            BusPriorityMixLimiter limiter (makeBoundaryOptions (48000.0, 0.0f, 0.0f));
            limiter.addBus (0, 0, 0.0f, { 0 });

            AudioBuffer<float> input (1, 128);
            AudioBuffer<float> output (1, 128);
            input.clear();
            input.getWritePointer (0)[0] = 2.0f;

            limiter.processBlock (input, output);

            expectEquals (limiter.getLookaheadSamples(), 0);
            expectEquals (limiter.getLatencySamples(), 0);
            expectWithinAbsoluteError (output.getReadPointer (0)[0], 1.0f, 1.0e-6f);
            expectWithinAbsoluteError (output.getReadPointer (0)[1], 0.0f, 0.0f);
            expect (bufferPeakMagnitude (output) <= 1.0f + 1.0e-6f);

            limiter.setLookaheadMs (0.0f);
            expectEquals (limiter.getLookaheadSamples(), 0);
        }

        beginTest ("Sample-rate switching recalculates lookahead and preserves the table");
        {
            auto options = makeBoundaryOptions (44100.0, 10.0f, -0.1f);
            options.peakHoldMs = 100.0f;
            BusPriorityMixLimiter limiter (options);

            std::vector<int> busIds;
            busIds.reserve (64);

            for (int channel = 0; channel < 64; ++channel)
                busIds.push_back (limiter.addBus (channel % 8, channel, 0.0f, { channel }));

            limiter.setBusPriority (busIds[0], 9);
            limiter.setBusGainDb (busIds[1], -3.0f);

            AudioBuffer<float> input (64, 128);
            AudioBuffer<float> output (2, 128);
            fillConstant (input, 1.0f);

            const float ceiling = Decibels::decibelsToGain (-0.1f);
            float observedOutputPeak = 0.0f;

            for (int block = 0; block < 5; ++block)
            {
                limiter.processBlock (input, output);
                observedOutputPeak = jmax (observedOutputPeak, bufferPeakMagnitude (output));
            }

            limiter.prepare (48000.0, 128);
            expectEquals (limiter.getLookaheadSamples(), 480);
            expectEquals (static_cast<int> (limiter.getBusTable().size()), 64);
            expectEquals (limiter.getBusTable()[0].priority, 9);
            expectWithinAbsoluteError (limiter.getBusTable()[1].gainDb, -3.0f, 1.0e-6f);
            expectEquals (limiter.getStatistics().blocksProcessed, static_cast<std::uint64_t> (0));

            for (int block = 0; block < 10; ++block)
            {
                limiter.processBlock (input, output);
                observedOutputPeak = jmax (observedOutputPeak, bufferPeakMagnitude (output));
            }

            limiter.prepare (96000.0, 128);
            expectEquals (limiter.getLookaheadSamples(), 960);

            for (int block = 0; block < 20; ++block)
            {
                limiter.processBlock (input, output);
                observedOutputPeak = jmax (observedOutputPeak, bufferPeakMagnitude (output));
            }

            expect (observedOutputPeak <= ceiling + 1.0e-5f);
            expectEquals (limiter.getStatistics().blocksProcessed, static_cast<std::uint64_t> (20));
            expectEquals (static_cast<int> (limiter.getBusTable().size()), 64);
        }
    }
};

static BusPriorityLimiterTests busPriorityLimiterTests;

} // namespace juce
