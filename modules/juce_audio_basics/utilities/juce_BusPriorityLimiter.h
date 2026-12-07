/*
  ==============================================================================

  BusPriorityMixLimiter

  A block-based mixing bus table with priority-aware gain staging, a lookahead
  peak limiter, peak hold meters, and overload statistics.

  ==============================================================================
*/

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace juce
{

//==============================================================================
/** Configuration for BusPriorityMixLimiter. */
struct BusPriorityLimiterOptions
{
    double sampleRate = 48000.0;
    int maxBlockSize = 128;

    /** Master safety ceiling in dBFS, clamped to [-60, 0]. */
    float ceilingDb = -0.1f;

    /** Lookahead time in milliseconds. Zero disables the delay/window advance. */
    float lookaheadMs = 5.0f;

    /** Peak-hold duration in milliseconds. Zero makes the held value track the block peak. */
    float peakHoldMs = 1000.0f;

    /** Master level at which priority-based bus ducking starts. */
    float priorityStartDb = -12.0f;

    /** Maximum extra attenuation applied to the lowest-priority bus. */
    float priorityMaxReductionDb = 6.0f;
};

//==============================================================================
/** Per-bus limiter and metering state stored in the bus table. */
struct BusLimiterState
{
    /** Peak of the summed source channels before the bus gain. */
    float sourcePeak = 0.0f;

    /** Peak after the configured bus gain, before priority ducking and master limiting. */
    float inputPeak = 0.0f;

    /** Linear gain contributed by priority ducking. */
    float priorityGain = 1.0f;
    float priorityGainDb = 0.0f;

    /** Minimum/sample-block master limiter gain applied to the mix. */
    float limiterGain = 1.0f;
    float limiterGainDb = 0.0f;

    /** Product of configured, priority, and limiter gains. */
    float totalGain = 1.0f;
    float totalGainDb = 0.0f;

    /** Positive attenuation from priority ducking plus limiting, in dB. */
    float gainReductionDb = 0.0f;

    /** Estimated post-limiter peak for this bus contribution. */
    float outputPeak = 0.0f;

    /** Peak-hold meter value. */
    float heldPeak = 0.0f;
    int peakHoldRemainingSamples = 0;

    std::uint64_t overloadBlocks = 0;
    std::uint64_t overloadSamples = 0;
};

//==============================================================================
/** One row of the required bus-priority-gain-limiter state table. */
struct BusRow
{
    int busId = -1;
    int groupId = 0;
    int priority = 0;

    float gainDb = 0.0f;
    float linearGain = 1.0f;
    bool muted = false;

    /** Input buffer channel indices summed by this bus. */
    std::vector<int> channelIndices;

    BusLimiterState limiter;
};

using BusPriorityTable = std::vector<BusRow>;

//==============================================================================
/** Aggregate overload counters and peak statistics. */
struct BusOverloadStatistics
{
    std::uint64_t blocksProcessed = 0;
    std::uint64_t overloadBlocks = 0;
    std::uint64_t overloadSamples = 0;
    std::uint64_t clippedSamples = 0;

    float maximumInputPeak = 0.0f;
    float maximumOutputPeak = 0.0f;
    float maximumGainReductionDb = 0.0f;
    float peakHold = 0.0f;

    void reset() noexcept
    {
        *this = BusOverloadStatistics{};
    }

    double getOverloadBlockRatio() const noexcept
    {
        return blocksProcessed == 0 ? 0.0
                                    : static_cast<double> (overloadBlocks) / static_cast<double> (blocksProcessed);
    }
};

//==============================================================================
/**
    Priority-grouped mixing bus processor with a lookahead peak limiter.

    The processor accepts a multi-channel JUCE AudioBuffer whose channels are
    assigned to registered buses. Each bus sums its assigned channels, applies
    its gain and mute state, and receives priority-dependent ducking. The
    summed master is delayed by the configured lookahead and protected by a
    block-safe peak gain. Every processBlock() call refreshes the complete bus
    table and all associated limiter/statistics state.

    The processor is intended for fixed-size audio blocks after prepare().
    All runtime buffers are allocated during preparation or bus configuration;
    processBlock() performs no heap allocation.

    @tags{Audio}
*/
class BusPriorityMixLimiter
{
public:
    //==============================================================================
    BusPriorityMixLimiter()
    {
        initialise();
    }

    explicit BusPriorityMixLimiter (const BusPriorityLimiterOptions& newOptions)
        : options (newOptions)
    {
        initialise();
    }

    //==============================================================================
    /** Reconfigures sample rate and block capacity while preserving bus rows. */
    void prepare (double newSampleRate, int newMaxBlockSize = 128)
    {
        options.sampleRate = newSampleRate;
        options.maxBlockSize = newMaxBlockSize;
        initialise();
    }

    /** Reconfigures all options while preserving registered bus rows. */
    void prepare (const BusPriorityLimiterOptions& newOptions)
    {
        options = newOptions;
        initialise();
    }

    /** Resets delay lines, meters, and statistics without removing buses. */
    void reset()
    {
        initialise();
    }

    //==============================================================================
    /** Adds a bus and returns its stable identifier. */
    int addBus (int groupId = 0,
                int priority = 0,
                float gainDb = 0.0f,
                std::vector<int> channelIndices = {})
    {
        BusRow row;
        row.busId = nextBusId++;
        row.groupId = groupId;
        row.priority = jmax (0, priority);
        row.gainDb = gainDb;
        row.linearGain = gainToLinear (gainDb);
        row.channelIndices = std::move (channelIndices);

        table.push_back (std::move (row));
        return table.back().busId;
    }

    bool removeBus (int busId)
    {
        const auto it = std::find_if (table.begin(), table.end(),
                                      [busId] (const BusRow& row) { return row.busId == busId; });

        if (it == table.end())
            return false;

        table.erase (it);
        return true;
    }

    void clearBuses()
    {
        table.clear();
        nextBusId = 1;
    }

    bool setBusPriority (int busId, int newPriority)
    {
        if (auto* row = findBus (busId))
        {
            row->priority = jmax (0, newPriority);
            return true;
        }

        return false;
    }

    bool setBusGroup (int busId, int newGroupId)
    {
        if (auto* row = findBus (busId))
        {
            row->groupId = newGroupId;
            return true;
        }

        return false;
    }

    bool setBusGainDb (int busId, float newGainDb)
    {
        if (auto* row = findBus (busId))
        {
            row->gainDb = newGainDb;
            row->linearGain = gainToLinear (newGainDb);
            return true;
        }

        return false;
    }

    bool setBusMuted (int busId, bool shouldBeMuted)
    {
        if (auto* row = findBus (busId))
        {
            row->muted = shouldBeMuted;
            return true;
        }

        return false;
    }

    void setLookaheadMs (float newLookaheadMs)
    {
        options.lookaheadMs = jmax (0.0f, newLookaheadMs);
        lookaheadSamples = millisecondsToSamples (options.lookaheadMs, options.sampleRate);
        allocateDelayStorage();
        totalInputSamples = 0;
    }

    void setPeakHoldMs (float newPeakHoldMs)
    {
        options.peakHoldMs = jmax (0.0f, newPeakHoldMs);
        peakHoldSamples = millisecondsToSamples (options.peakHoldMs, options.sampleRate);
    }

    void setCeilingDb (float newCeilingDb)
    {
        options.ceilingDb = jlimit (-60.0f, 0.0f, newCeilingDb);
        ceilingGain = gainToLinear (options.ceilingDb);
    }

    void setPriorityMaxReductionDb (float newMaxReductionDb)
    {
        options.priorityMaxReductionDb = jmax (0.0f, newMaxReductionDb);
    }

    //==============================================================================
    const BusPriorityTable& getBusTable() const noexcept { return table; }
    const BusOverloadStatistics& getStatistics() const noexcept { return statistics; }

    int getLookaheadSamples() const noexcept { return lookaheadSamples; }
    int getLatencySamples() const noexcept { return lookaheadSamples; }
    double getSampleRate() const noexcept { return options.sampleRate; }
    bool isPrepared() const noexcept { return prepared; }

    //==============================================================================
    /**
        Mixes the assigned input channels into the output buffer and updates
        every BusRow and the aggregate statistics. Input and output buffers must
        not alias. The output may have one or more channels; the protected mono
        master is duplicated to all output channels.
    */
    void processBlock (const AudioBuffer<float>& input, AudioBuffer<float>& output)
    {
        jassert (prepared);
        jassert (input.getNumSamples() == output.getNumSamples());

        const int numSamples = input.getNumSamples();

        if (numSamples <= 0)
            return;

        jassert (output.getNumChannels() > 0);

        const int numInputChannels = input.getNumChannels();
        (void) numInputChannels;
        const int numOutputChannels = output.getNumChannels();

        ensureBlockStorage (numSamples);

        std::fill (configuredMix.begin(), configuredMix.begin() + numSamples, 0.0f);

        for (size_t rowIndex = 0; rowIndex < table.size(); ++rowIndex)
        {
            auto& row = table[rowIndex];
            auto& state = row.limiter;
            state.sourcePeak = 0.0f;
            state.inputPeak = 0.0f;

            float* busSignal = busSignalStorage.data() + rowIndex * static_cast<size_t> (signalStride);
            std::fill (busSignal, busSignal + numSamples, 0.0f);

            if (row.muted || row.channelIndices.empty())
                continue;

            for (int channelIndex : row.channelIndices)
            {
                jassert (isPositiveAndBelow (channelIndex, numInputChannels));
                const float* source = input.getReadPointer (channelIndex);

                for (int sample = 0; sample < numSamples; ++sample)
                    busSignal[sample] += source[sample];
            }

            std::uint64_t rowOverloadSamples = 0;

            for (int sample = 0; sample < numSamples; ++sample)
            {
                const float sourceSample = busSignal[sample];
                state.sourcePeak = jmax (state.sourcePeak, std::abs (sourceSample));

                const float busSample = sourceSample * row.linearGain;
                busSignal[sample] = busSample;
                state.inputPeak = jmax (state.inputPeak, std::abs (busSample));
                configuredMix[sample] += busSample;

                if (std::abs (busSample) > ceilingGain)
                    ++rowOverloadSamples;
            }

            state.overloadSamples += rowOverloadSamples;

            if (state.inputPeak > ceilingGain)
                ++state.overloadBlocks;
        }

        const float configuredPeak = peakMagnitude (configuredMix.data(), numSamples);
        const float prioritySeverity = calculatePrioritySeverity (configuredPeak);
        const int highestPriority = getHighestPriority();

        for (auto& row : table)
        {
            auto& state = row.limiter;

            if (row.muted)
            {
                state.priorityGain = 0.0f;
                state.priorityGainDb = -100.0f;
                continue;
            }

            const float normalizedPriority = highestPriority > 0
                ? jlimit (0.0f, 1.0f,
                          static_cast<float> (row.priority + 1)
                          / static_cast<float> (highestPriority + 1))
                : 1.0f;

            const float priorityReductionDb = options.priorityMaxReductionDb
                                            * prioritySeverity
                                            * (1.0f - normalizedPriority);

            state.priorityGainDb = -priorityReductionDb;
            state.priorityGain = gainToLinear (state.priorityGainDb);
        }

        std::fill (finalMix.begin(), finalMix.begin() + numSamples, 0.0f);

        std::uint64_t blockOverloadSamples = 0;
        std::uint64_t blockClippedSamples = 0;

        for (size_t rowIndex = 0; rowIndex < table.size(); ++rowIndex)
        {
            const auto& row = table[rowIndex];

            if (row.muted || row.channelIndices.empty())
                continue;

            const float* busSignal = busSignalStorage.data()
                                    + rowIndex * static_cast<size_t> (signalStride);
            const float priorityGain = row.limiter.priorityGain;

            for (int sample = 0; sample < numSamples; ++sample)
            {
                finalMix[sample] += busSignal[sample] * priorityGain;
            }
        }

        float preLimitPeak = 0.0f;

        for (int sample = 0; sample < numSamples; ++sample)
        {
            const float magnitude = std::abs (finalMix[sample]);
            preLimitPeak = jmax (preLimitPeak, magnitude);

            if (magnitude > ceilingGain)
                ++blockOverloadSamples;

            if (magnitude > 1.0f)
                ++blockClippedSamples;
        }

        for (int sample = 0; sample < numSamples; ++sample)
        {
            const auto ringIndex = static_cast<size_t> (
                (totalInputSamples + static_cast<std::uint64_t> (sample))
                % static_cast<std::uint64_t> (ringCapacity));
            delayRing[ringIndex] = finalMix[sample];
        }

        const int windowLength = numSamples + lookaheadSamples;
        const std::int64_t windowStart = static_cast<std::int64_t> (totalInputSamples)
                                       - static_cast<std::int64_t> (lookaheadSamples);

        float lookaheadPeak = 0.0f;

        for (int offset = 0; offset < windowLength; ++offset)
        {
            const std::int64_t globalSample = windowStart + offset;
            float delayedSample = 0.0f;

            if (globalSample >= 0)
            {
                const auto ringIndex = static_cast<size_t> (
                    static_cast<std::uint64_t> (globalSample)
                    % static_cast<std::uint64_t> (ringCapacity));
                delayedSample = delayRing[ringIndex];
            }

            windowScratch[offset] = delayedSample;
            lookaheadPeak = jmax (lookaheadPeak, std::abs (delayedSample));
        }

        float limiterGain = 1.0f;

        if (lookaheadPeak > ceilingGain)
            limiterGain = ceilingGain / lookaheadPeak;

        limiterGain = jmin (1.0f, limiterGain);
        const float limiterGainDb = gainToDb (limiterGain);

        float outputPeak = 0.0f;

        for (int channel = 0; channel < numOutputChannels; ++channel)
        {
            float* destination = output.getWritePointer (channel);

            for (int sample = 0; sample < numSamples; ++sample)
            {
                float limitedSample = windowScratch[sample] * limiterGain;
                limitedSample = jlimit (-ceilingGain, ceilingGain, limitedSample);
                destination[sample] = limitedSample;
                outputPeak = jmax (outputPeak, std::abs (limitedSample));
            }
        }

        ++statistics.blocksProcessed;
        statistics.maximumInputPeak = jmax (statistics.maximumInputPeak, preLimitPeak);
        statistics.maximumOutputPeak = jmax (statistics.maximumOutputPeak, outputPeak);
        statistics.maximumGainReductionDb = jmax (statistics.maximumGainReductionDb,
                                                   jmax (0.0f, -limiterGainDb));

        if (preLimitPeak > ceilingGain)
            ++statistics.overloadBlocks;

        statistics.overloadSamples += blockOverloadSamples;
        statistics.clippedSamples += blockClippedSamples;

        updatePeakHold (statistics.peakHold,
                        globalPeakHoldRemainingSamples,
                        outputPeak,
                        numSamples,
                        peakHoldSamples);

        for (auto& row : table)
        {
            auto& state = row.limiter;
            state.limiterGain = limiterGain;
            state.limiterGainDb = limiterGainDb;
            state.totalGain = row.linearGain * state.priorityGain * limiterGain;
            state.totalGainDb = row.gainDb + state.priorityGainDb + limiterGainDb;
            state.gainReductionDb = jmax (0.0f, -(state.priorityGainDb + limiterGainDb));
            state.outputPeak = row.muted
                ? 0.0f
                : state.inputPeak * state.priorityGain * limiterGain;

            updatePeakHold (state.heldPeak,
                            state.peakHoldRemainingSamples,
                            state.outputPeak,
                            numSamples,
                            peakHoldSamples);
        }

        totalInputSamples += static_cast<std::uint64_t> (numSamples);
    }

private:
    //==============================================================================
    void initialise()
    {
        jassert (options.sampleRate > 0.0);
        jassert (options.maxBlockSize > 0);

        options.ceilingDb = jlimit (-60.0f, 0.0f, options.ceilingDb);
        options.lookaheadMs = jmax (0.0f, options.lookaheadMs);
        options.peakHoldMs = jmax (0.0f, options.peakHoldMs);
        options.priorityStartDb = jlimit (-60.0f, 0.0f, options.priorityStartDb);
        options.priorityMaxReductionDb = jmax (0.0f, options.priorityMaxReductionDb);

        lookaheadSamples = millisecondsToSamples (options.lookaheadMs, options.sampleRate);
        peakHoldSamples = millisecondsToSamples (options.peakHoldMs, options.sampleRate);
        ceilingGain = gainToLinear (options.ceilingDb);

        signalStride = options.maxBlockSize;
        busSignalStorage.assign (static_cast<size_t> (options.maxBlockSize) * table.size(), 0.0f);
        configuredMix.assign (static_cast<size_t> (options.maxBlockSize), 0.0f);
        finalMix.assign (static_cast<size_t> (options.maxBlockSize), 0.0f);
        windowScratch.assign (static_cast<size_t> (options.maxBlockSize + lookaheadSamples), 0.0f);

        allocateDelayStorage();

        totalInputSamples = 0;
        globalPeakHoldRemainingSamples = 0;
        statistics.reset();

        for (auto& row : table)
            resetRowState (row.limiter, peakHoldSamples);

        prepared = true;
    }

    void allocateDelayStorage()
    {
        ringCapacity = options.maxBlockSize + lookaheadSamples + 1;
        delayRing.assign (static_cast<size_t> (ringCapacity), 0.0f);
    }

    void ensureBlockStorage (int numSamples)
    {
        const int scratchSize = jmax (options.maxBlockSize, numSamples);

        if (static_cast<int> (configuredMix.size()) < scratchSize)
            configuredMix.resize (static_cast<size_t> (scratchSize), 0.0f);

        if (static_cast<int> (finalMix.size()) < scratchSize)
            finalMix.resize (static_cast<size_t> (scratchSize), 0.0f);

        const int requiredWindowSize = numSamples + lookaheadSamples;

        if (static_cast<int> (windowScratch.size()) < requiredWindowSize)
            windowScratch.resize (static_cast<size_t> (requiredWindowSize), 0.0f);

        const int requiredRingCapacity = numSamples + lookaheadSamples + 1;

        if (ringCapacity < requiredRingCapacity)
        {
            ringCapacity = requiredRingCapacity;
            delayRing.assign (static_cast<size_t> (ringCapacity), 0.0f);
            totalInputSamples = 0;
        }

        signalStride = scratchSize;
        const size_t requiredBusSignalStorage = table.size() * static_cast<size_t> (scratchSize);

        if (busSignalStorage.size() < requiredBusSignalStorage)
            busSignalStorage.resize (requiredBusSignalStorage, 0.0f);
    }

    BusRow* findBus (int busId)
    {
        const auto it = std::find_if (table.begin(), table.end(),
                                      [busId] (const BusRow& row) { return row.busId == busId; });
        return it == table.end() ? nullptr : &*it;
    }

    int getHighestPriority() const noexcept
    {
        int highest = 0;

        for (const auto& row : table)
            highest = jmax (highest, row.priority);

        return highest;
    }

    float calculatePrioritySeverity (float configuredPeak) const noexcept
    {
        if (configuredPeak <= 0.0f)
            return 0.0f;

        const float configuredDb = gainToDb (configuredPeak);
        const float rangeDb = jmax (1.0e-6f, options.ceilingDb - options.priorityStartDb);

        return jlimit (0.0f, 1.0f,
                       (configuredDb - options.priorityStartDb) / rangeDb);
    }

    static void resetRowState (BusLimiterState& state, int holdSamples) noexcept
    {
        state = BusLimiterState{};
        state.peakHoldRemainingSamples = holdSamples;
    }

    static void updatePeakHold (float& heldPeak,
                                int& remainingSamples,
                                float currentPeak,
                                int blockSamples,
                                int holdSamples) noexcept
    {
        if (currentPeak >= heldPeak)
        {
            heldPeak = currentPeak;
            remainingSamples = holdSamples;
            return;
        }

        remainingSamples = jmax (0, remainingSamples - blockSamples);

        if (remainingSamples == 0)
            heldPeak = currentPeak;
    }

    static int millisecondsToSamples (float milliseconds, double sampleRate) noexcept
    {
        return jmax (0, roundToInt (milliseconds * static_cast<float> (sampleRate) / 1000.0f));
    }

    static float gainToLinear (float gainDb) noexcept
    {
        return Decibels::decibelsToGain (gainDb, -1000.0f);
    }

    static float gainToDb (float linearGain) noexcept
    {
        return Decibels::gainToDecibels (linearGain, -100.0f);
    }

    static float peakMagnitude (const float* data, int numSamples) noexcept
    {
        float peak = 0.0f;

        for (int sample = 0; sample < numSamples; ++sample)
            peak = jmax (peak, std::abs (data[sample]));

        return peak;
    }

    //==============================================================================
    BusPriorityLimiterOptions options;
    BusPriorityTable table;
    BusOverloadStatistics statistics;

    std::vector<float> busSignalStorage;
    std::vector<float> configuredMix;
    std::vector<float> finalMix;
    std::vector<float> windowScratch;
    std::vector<float> delayRing;

    std::uint64_t totalInputSamples = 0;
    int globalPeakHoldRemainingSamples = 0;
    int nextBusId = 1;
    int signalStride = 0;
    int lookaheadSamples = 0;
    int peakHoldSamples = 0;
    int ringCapacity = 0;
    float ceilingGain = 1.0f;
    bool prepared = false;
};

using BusPriorityLimiter = BusPriorityMixLimiter;
using BusPriorityLimiterTable = BusPriorityTable;

} // namespace juce
