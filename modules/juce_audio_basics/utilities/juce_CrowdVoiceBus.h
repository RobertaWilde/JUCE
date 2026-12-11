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

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace juce
{

//==============================================================================
/** The role of a source in a crowded scene. */
enum class CrowdSourceRole : std::uint32_t
{
    voice = 0,
    ambience = 1
};

//==============================================================================
/** Configuration for CrowdVoiceBus. */
struct CrowdVoiceBusOptions
{
    double sampleRate = 48000.0;
    int maxBlockSize = 128;

    /** Maximum short-term RMS level of the mixed bus, in dBFS.
        The default leaves the resulting mix around -18 dBFS RMS.
    */
    float loudnessBudgetDb = -18.0f;

    /** Hard block-peak ceiling in dBFS. */
    float peakCeilingDb = -0.1f;

    /** Relative gain applied to voice sources while any voice is active. */
    float voicePriorityDb = 6.0f;

    /** Additional attenuation applied to ambience while any voice is active. */
    float ambienceDuckDb = 6.0f;

    /** Release time of the loudness/peak envelope. */
    float releaseMs = 250.0f;

    /** Time used to smooth source gain changes. */
    float sourceGainSmoothingMs = 10.0f;

    /** Enables the RMS budget. Peak protection remains active when disabled. */
    bool loudnessBudgetEnabled = true;
};

//==============================================================================
/** Per-block telemetry for the most recently rendered block. */
struct CrowdVoiceBlockReport
{
    std::uint64_t blockIndex = 0;
    std::uint64_t renderedSamples = 0;
    int activeSources = 0;
    int activeVoiceSources = 0;

    float inputRmsDb = -std::numeric_limits<float>::infinity();
    float outputRmsDb = -std::numeric_limits<float>::infinity();
    float inputPeak = 0.0f;
    float outputPeak = 0.0f;
    float busGainDb = 0.0f;
    float peakLimiterGainDb = 0.0f;

    std::uint32_t clippedSamples = 0;
    bool loudnessBudgetEngaged = false;
    bool peakLimiterEngaged = false;
};

//==============================================================================
/** Aggregate statistics accumulated over all accepted blocks. */
struct CrowdVoiceBusStatistics
{
    std::uint64_t blocksProcessed = 0;
    std::uint64_t renderedSamples = 0;
    std::uint64_t budgetEngagedBlocks = 0;
    std::uint64_t peakLimiterBlocks = 0;
    std::uint64_t clippedSamples = 0;
    std::uint64_t rejectedConcurrentBlocks = 0;
    std::uint64_t rejectedOversizeBlocks = 0;

    float maximumInputPeak = 0.0f;
    float maximumOutputPeak = 0.0f;
    double integratedInputLoudnessDb = -std::numeric_limits<double>::infinity();
    double integratedOutputLoudnessDb = -std::numeric_limits<double>::infinity();
};

//==============================================================================
/**
    A real-time-safe bus for mixing many short sound sources in a game scene.

    The bus addresses the failure mode where adding sources increases the
    summed level until the dialogue is buried and the hardware bus clips:

      - Source roles provide dialogue protection. While any voice source is
        active, voices receive voicePriorityDb and ambience receives a further
        ambienceDuckDb of attenuation.
      - After source gains are applied, the block RMS is measured. The bus is
        attenuated whenever the measured RMS exceeds loudnessBudgetDb.
      - The block peak is independently bounded to peakCeilingDb. Gains attack
        immediately and release smoothly, so every finite input sample is
        delivered below full scale without a hard clipper.
      - Source registration and parameter updates use atomics. The render path
        takes no mutex, allocates no memory and rejects concurrent re-entry,
        making control callbacks safe to run alongside the audio callback.
      - Time is advanced only by an unsigned 64-bit sample counter. No
        accumulated floating-point time is used, so a two-hour programme cannot
        drift due to timer accumulation or block-size changes.

    Sources are addressed by stable integer IDs returned from addSource().
    sourceChannels is indexed by those IDs; a null entry is ignored. The caller
    must keep each non-null source pointer valid until tryProcessBlock() returns.
    Sources are mono and are copied to every output channel.

    prepare(), reset() and releaseResources() must not run concurrently with
    tryProcessBlock(). Source registration, removal, role changes and gain
    changes may run concurrently with rendering.

    @tags{Audio}
*/
class CrowdVoiceBus
{
public:
    //==============================================================================
    static constexpr int maxSources = 256;

    CrowdVoiceBus() = default;

    explicit CrowdVoiceBus (const CrowdVoiceBusOptions& newOptions)
    {
        prepare (newOptions);
    }

    ~CrowdVoiceBus() = default;

    CrowdVoiceBus (const CrowdVoiceBus&) = delete;
    CrowdVoiceBus& operator= (const CrowdVoiceBus&) = delete;

    //==============================================================================
    /** Allocates all render buffers and resets DSP state while preserving sources. */
    void prepare (const CrowdVoiceBusOptions& newOptions)
    {
        options = sanitiseOptions (newOptions);
        sampleRate = options.sampleRate;
        maxBlockSize = options.maxBlockSize;

        mixBuffer.assign (static_cast<std::size_t> (maxBlockSize), 0.0f);
        activeSources.fill ({});

        const auto releaseSeconds = static_cast<double> (options.releaseMs) * 0.001;
        const auto blockSeconds = static_cast<double> (maxBlockSize) / sampleRate;
        releaseCoefficient = releaseSeconds <= 0.0
                           ? 1.0f
                           : static_cast<float> (1.0 - std::exp (-blockSeconds / releaseSeconds));

        const auto smoothingSeconds = static_cast<double> (options.sourceGainSmoothingMs) * 0.001;
        maximumSourceGainChange = smoothingSeconds <= 0.0
                                ? 1.0f
                                : static_cast<float> (1.0 - std::exp (-blockSeconds / smoothingSeconds));

        resetDspState();
    }

    /** Convenience overload for a fixed block size and 48 kHz-style defaults. */
    void prepare (double newSampleRate, int newMaxBlockSize = 128)
    {
        auto newOptions = options;
        newOptions.sampleRate = newSampleRate;
        newOptions.maxBlockSize = newMaxBlockSize;
        prepare (newOptions);
    }

    /** Resets envelopes, reports and clocks without removing sources. */
    void reset()
    {
        resetDspState();
    }

    /** Releases the render buffer. Do not call during rendering. */
    void releaseResources()
    {
        mixBuffer.clear();
        mixBuffer.shrink_to_fit();
        activeSources.fill ({});
        maxBlockSize = 0;
    }

    //==============================================================================
    /** Adds a source and returns its ID, or -1 when the table is full. */
    int addSource (CrowdSourceRole role = CrowdSourceRole::ambience,
                   float gainDb = 0.0f) noexcept
    {
        for (int sourceId = 0; sourceId < maxSources; ++sourceId)
        {
            auto& slot = sourceSlots[static_cast<std::size_t> (sourceId)];
            std::uint32_t expected = freeState;

            if (! slot.state.compare_exchange_strong (expected,
                                                       initialisingState,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire))
                continue;

            const auto safeRole = role == CrowdSourceRole::voice
                                ? CrowdSourceRole::voice
                                : CrowdSourceRole::ambience;
            const auto safeGain = std::isfinite (gainDb) ? gainDb : 0.0f;
            slot.role.store (static_cast<std::uint32_t> (safeRole), std::memory_order_relaxed);
            slot.gainBits.store (floatToBits (decibelsToGain (safeGain)),
                                 std::memory_order_relaxed);
            slot.generation.fetch_add (1, std::memory_order_relaxed);
            slot.state.store (activeState, std::memory_order_release);
            return sourceId;
        }

        return -1;
    }

    /** Removes a source. The caller retains ownership of the source data. */
    bool removeSource (int sourceId) noexcept
    {
        if (! isValidSourceId (sourceId))
            return false;

        auto& slot = sourceSlots[static_cast<std::size_t> (sourceId)];
        std::uint32_t expected = activeState;
        return slot.state.compare_exchange_strong (expected,
                                                   freeState,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire);
    }

    bool setSourceRole (int sourceId, CrowdSourceRole newRole) noexcept
    {
        if (! isSourceActive (sourceId))
            return false;

        const auto safeRole = newRole == CrowdSourceRole::voice
                            ? CrowdSourceRole::voice
                            : CrowdSourceRole::ambience;
        sourceSlots[static_cast<std::size_t> (sourceId)]
            .role.store (static_cast<std::uint32_t> (safeRole), std::memory_order_release);
        return true;
    }

    bool setSourceGainDb (int sourceId, float newGainDb) noexcept
    {
        if (! isSourceActive (sourceId))
            return false;

        const auto finiteGain = std::isfinite (newGainDb) ? newGainDb : 0.0f;
        sourceSlots[static_cast<std::size_t> (sourceId)]
            .gainBits.store (floatToBits (decibelsToGain (finiteGain)),
                             std::memory_order_release);
        return true;
    }

    bool isSourceActive (int sourceId) const noexcept
    {
        return isValidSourceId (sourceId)
            && sourceSlots[static_cast<std::size_t> (sourceId)]
                   .state.load (std::memory_order_acquire) == activeState;
    }

    int getActiveSourceCount() const noexcept
    {
        int count = 0;

        for (const auto& slot : sourceSlots)
            if (slot.state.load (std::memory_order_acquire) == activeState)
                ++count;

        return count;
    }

    //==============================================================================
    /**
        Mixes one block and applies the loudness and peak budgets.

        @returns true when the block was rendered. False is returned for an
        invalid block, an oversized block, or a concurrent renderer. A false
        result leaves both the output and the sample clock untouched.
    */
    bool tryProcessBlock (const float* const* sourceChannels,
                          int numSourceChannels,
                          float* const* outputChannels,
                          int numOutputChannels,
                          int numSamples) noexcept
    {
        if (renderInProgress.exchange (true, std::memory_order_acq_rel))
        {
            rejectedConcurrentBlocks.fetch_add (1, std::memory_order_relaxed);
            return false;
        }

        const auto releaseRenderer = RendererGuard { renderInProgress };

        if (numSamples <= 0
            || numSamples > maxBlockSize
            || outputChannels == nullptr
            || numOutputChannels <= 0
            || (numSourceChannels > 0 && sourceChannels == nullptr))
        {
            if (numSamples > maxBlockSize)
                rejectedOversizeBlocks.fetch_add (1, std::memory_order_relaxed);

            return false;
        }

        const auto numSourceEntries = std::clamp (numSourceChannels, 0, maxSources);
        const auto voiceGain = decibelsToGain (options.voicePriorityDb);
        const auto ambienceGainWhileVoice = decibelsToGain (-options.ambienceDuckDb);

        std::fill (mixBuffer.begin(), mixBuffer.begin() + numSamples, 0.0f);

        int numVoice = 0;
        bool anyVoiceActive = false;

        int activeCount = 0;
        for (int sourceId = 0; sourceId < maxSources; ++sourceId)
        {
            auto& slot = sourceSlots[static_cast<std::size_t> (sourceId)];

            if (slot.state.load (std::memory_order_acquire) != activeState
                || sourceId >= numSourceEntries
                || sourceChannels[sourceId] == nullptr)
                continue;

            const auto isVoice = static_cast<CrowdSourceRole> (
                slot.role.load (std::memory_order_acquire)) == CrowdSourceRole::voice;

            const auto userGain = bitsToFloat (slot.gainBits.load (std::memory_order_acquire));
            const auto generation = slot.generation.load (std::memory_order_acquire);
            anyVoiceActive = anyVoiceActive || isVoice;
            if (isVoice)
                ++numVoice;

            activeSources[static_cast<std::size_t> (activeCount++)] = {
                sourceId, sourceChannels[sourceId], userGain, 0.0f, 0.0f, generation, isVoice
            };
        }

        const auto maxChange = maximumSourceGainChange;
        auto* mix = mixBuffer.data();

        for (int sourceIndex = 0; sourceIndex < activeCount; ++sourceIndex)
        {
            auto& source = activeSources[static_cast<std::size_t> (sourceIndex)];
            auto& slot = sourceSlots[static_cast<std::size_t> (source.id)];

            const auto roleGain = source.isVoice
                                ? (anyVoiceActive ? voiceGain : 1.0f)
                                : (anyVoiceActive ? ambienceGainWhileVoice : 1.0f);
            const auto targetGain = source.userGain * roleGain;

            if (slot.audioGeneration != source.generation)
            {
                slot.audioGain = targetGain;
                slot.audioGeneration = source.generation;
            }

            const auto limitedTarget = std::clamp (targetGain,
                                                   slot.audioGain - maxChange,
                                                   slot.audioGain + maxChange);
            const auto startGain = slot.audioGain;
            const auto endGain = limitedTarget;

            slot.audioGain = endGain;
            if (source.data == nullptr)
                continue;

            const auto gainStep = numSamples > 1
                                ? (endGain - startGain)
                                      / static_cast<float> (numSamples - 1)
                                : 0.0f;
            auto gain = startGain;
            if (startGain == 1.0f && endGain == 1.0f)
            {
                for (int sample = 0; sample < numSamples; ++sample)
                    mix[sample] += source.data[sample];
            }
            else
            {
                for (int sample = 0; sample < numSamples; ++sample)
                {
                    mix[sample] += source.data[sample] * gain;
                    gain += gainStep;
                }
            }
        }

        double inputEnergy = 0.0;
        float inputPeak = 0.0f;

        for (int sample = 0; sample < numSamples; ++sample)
        {
            const auto value = mixBuffer[static_cast<std::size_t> (sample)];

            if (! std::isfinite (value))
                continue;

            inputEnergy += static_cast<double> (value) * static_cast<double> (value);
            inputPeak = std::max (inputPeak, std::abs (value));
        }

        const auto inputRms = static_cast<float> (
            std::sqrt (inputEnergy / static_cast<double> (numSamples)));
        const auto budgetGain = options.loudnessBudgetEnabled
                              ? computeGainForRms (inputRms, decibelsToGain (options.loudnessBudgetDb))
                              : 1.0f;
        const auto peakCeiling = std::min (decibelsToGain (options.peakCeilingDb),
                                           1.0f - 1.0e-6f);
        const auto peakGain = computeGainForPeak (inputPeak, peakCeiling);
        const auto desiredGain = std::min ({ 1.0f, budgetGain, peakGain });

        float gainStart;
        float gainEnd;

        if (desiredGain < currentBusGain)
        {
            currentBusGain = desiredGain;
            gainStart = currentBusGain;
            gainEnd = currentBusGain;
        }
        else
        {
            gainStart = currentBusGain;
            currentBusGain += (desiredGain - currentBusGain) * releaseCoefficient;
            gainEnd = currentBusGain;
        }

        const auto gainStep = numSamples > 1
                            ? (gainEnd - gainStart) / static_cast<float> (numSamples - 1)
                            : 0.0f;
        auto gain = gainStart;
        double outputEnergy = 0.0;
        float outputPeak = 0.0f;
        std::uint32_t clippedSamples = 0;

        for (int sample = 0; sample < numSamples; ++sample)
        {
            auto value = mixBuffer[static_cast<std::size_t> (sample)] * gain;

            if (! std::isfinite (value))
                value = 0.0f;

            if (value > 1.0f)
            {
                value = 1.0f;
                ++clippedSamples;
            }
            else if (value < -1.0f)
            {
                value = -1.0f;
                ++clippedSamples;
            }

            outputEnergy += static_cast<double> (value) * static_cast<double> (value);
            outputPeak = std::max (outputPeak, std::abs (value));

            for (int channel = 0; channel < numOutputChannels; ++channel)
                if (outputChannels[channel] != nullptr)
                    outputChannels[channel][sample] = value;

            gain += gainStep;
        }

        const auto outputRms = static_cast<float> (
            std::sqrt (outputEnergy / static_cast<double> (numSamples)));
        const auto nextBlockIndex = blockIndex + 1;
        const auto nextRenderedSamples = renderedSampleCount + static_cast<std::uint64_t> (numSamples);

        blockIndex = nextBlockIndex;
        renderedSampleCount = nextRenderedSamples;

        latestBlockIndex.store (blockIndex, std::memory_order_relaxed);
        latestRenderedSamples.store (renderedSampleCount, std::memory_order_relaxed);
        latestActiveSources.store (activeCount, std::memory_order_relaxed);
        latestActiveVoiceSources.store (numVoice, std::memory_order_relaxed);
        latestInputRmsDb.store (gainToDecibels (inputRms), std::memory_order_relaxed);
        latestOutputRmsDb.store (gainToDecibels (outputRms), std::memory_order_relaxed);
        latestInputPeak.store (inputPeak, std::memory_order_relaxed);
        latestOutputPeak.store (outputPeak, std::memory_order_relaxed);
        latestBusGainDb.store (gainToDecibels (currentBusGain), std::memory_order_relaxed);
        latestPeakLimiterGainDb.store (gainToDecibels (peakGain), std::memory_order_relaxed);
        latestClippedSamples.store (clippedSamples, std::memory_order_relaxed);
        latestBudgetEngaged.store (budgetGain < 1.0f, std::memory_order_relaxed);
        latestPeakLimiterEngaged.store (peakGain < budgetGain, std::memory_order_relaxed);
        blocksProcessed.fetch_add (1, std::memory_order_relaxed);
        totalRenderedSamples.fetch_add (static_cast<std::uint64_t> (numSamples),
                                        std::memory_order_relaxed);

        if (budgetGain < 1.0f)
            budgetEngagedBlocks.fetch_add (1, std::memory_order_relaxed);
        if (peakGain < budgetGain)
            peakLimiterBlocks.fetch_add (1, std::memory_order_relaxed);
        if (clippedSamples > 0)
            totalClippedSamples.fetch_add (clippedSamples, std::memory_order_relaxed);

        updateMaximum (maximumInputPeak, inputPeak);
        updateMaximum (maximumOutputPeak, outputPeak);
        inputEnergyAccumulator.store (
            inputEnergyAccumulator.load (std::memory_order_relaxed) + inputEnergy,
            std::memory_order_relaxed);
        outputEnergyAccumulator.store (
            outputEnergyAccumulator.load (std::memory_order_relaxed) + outputEnergy,
            std::memory_order_relaxed);
        measuredSampleAccumulator.fetch_add (static_cast<std::uint64_t> (numSamples),
                                             std::memory_order_relaxed);

        return true;
    }

    //==============================================================================
    CrowdVoiceBlockReport getLatestBlockReport() const noexcept
    {
        CrowdVoiceBlockReport report;
        report.blockIndex = latestBlockIndex.load (std::memory_order_relaxed);
        report.renderedSamples = latestRenderedSamples.load (std::memory_order_relaxed);
        report.activeSources = latestActiveSources.load (std::memory_order_relaxed);
        report.activeVoiceSources = latestActiveVoiceSources.load (std::memory_order_relaxed);
        report.inputRmsDb = latestInputRmsDb.load (std::memory_order_relaxed);
        report.outputRmsDb = latestOutputRmsDb.load (std::memory_order_relaxed);
        report.inputPeak = latestInputPeak.load (std::memory_order_relaxed);
        report.outputPeak = latestOutputPeak.load (std::memory_order_relaxed);
        report.busGainDb = latestBusGainDb.load (std::memory_order_relaxed);
        report.peakLimiterGainDb = latestPeakLimiterGainDb.load (std::memory_order_relaxed);
        report.clippedSamples = latestClippedSamples.load (std::memory_order_relaxed);
        report.loudnessBudgetEngaged = latestBudgetEngaged.load (std::memory_order_relaxed);
        report.peakLimiterEngaged = latestPeakLimiterEngaged.load (std::memory_order_relaxed);
        return report;
    }

    CrowdVoiceBusStatistics getStatistics() const noexcept
    {
        CrowdVoiceBusStatistics statistics;
        statistics.blocksProcessed = blocksProcessed.load (std::memory_order_relaxed);
        statistics.renderedSamples = totalRenderedSamples.load (std::memory_order_relaxed);
        statistics.budgetEngagedBlocks = budgetEngagedBlocks.load (std::memory_order_relaxed);
        statistics.peakLimiterBlocks = peakLimiterBlocks.load (std::memory_order_relaxed);
        statistics.clippedSamples = totalClippedSamples.load (std::memory_order_relaxed);
        statistics.rejectedConcurrentBlocks = rejectedConcurrentBlocks.load (std::memory_order_relaxed);
        statistics.rejectedOversizeBlocks = rejectedOversizeBlocks.load (std::memory_order_relaxed);
        statistics.maximumInputPeak = maximumInputPeak.load (std::memory_order_relaxed);
        statistics.maximumOutputPeak = maximumOutputPeak.load (std::memory_order_relaxed);

        const auto measuredSamples = measuredSampleAccumulator.load (std::memory_order_relaxed);
        if (measuredSamples > 0)
        {
            statistics.integratedInputLoudnessDb = energyToRmsDb (
                inputEnergyAccumulator.load (std::memory_order_relaxed), measuredSamples);
            statistics.integratedOutputLoudnessDb = energyToRmsDb (
                outputEnergyAccumulator.load (std::memory_order_relaxed), measuredSamples);
        }

        return statistics;
    }

    //==============================================================================
    std::uint64_t getRenderedSampleCount() const noexcept
    {
        return latestRenderedSamples.load (std::memory_order_acquire);
    }

    double getRenderedTimeSeconds() const noexcept
    {
        return sampleRate > 0.0
             ? static_cast<double> (latestRenderedSamples.load (std::memory_order_acquire))
                   / sampleRate
             : 0.0;
    }

    std::uint64_t getBlockCount() const noexcept
    {
        return latestBlockIndex.load (std::memory_order_acquire);
    }

    /** This bus is sample-aligned and introduces no delay. */
    int getLatencySamples() const noexcept
    {
        return 0;
    }

    double getSampleRate() const noexcept
    {
        return sampleRate;
    }

    CrowdVoiceBusOptions getOptions() const noexcept
    {
        return options;
    }

private:
    //==============================================================================
    static constexpr std::uint32_t freeState = 0;
    static constexpr std::uint32_t initialisingState = 1;
    static constexpr std::uint32_t activeState = 2;

    struct SourceSlot
    {
        std::atomic<std::uint32_t> state { freeState };
        std::atomic<std::uint32_t> role { static_cast<std::uint32_t> (CrowdSourceRole::ambience) };
        std::atomic<std::uint32_t> gainBits { floatToBits (1.0f) };
        std::atomic<std::uint32_t> generation { 0 };
        float audioGain = 1.0f;
        std::uint32_t audioGeneration = 0;
    };

    struct ActiveSource
    {
        int id = -1;
        const float* data = nullptr;
        float userGain = 1.0f;
        float startGain = 1.0f;
        float endGain = 1.0f;
        std::uint32_t generation = 0;
        bool isVoice = false;
    };

    struct RendererGuard
    {
        explicit RendererGuard (std::atomic<bool>& flagToUse) : flag (flagToUse) {}
        ~RendererGuard() { flag.store (false, std::memory_order_release); }

        std::atomic<bool>& flag;
    };

    //==============================================================================
    static std::uint32_t floatToBits (float value) noexcept
    {
        std::uint32_t bits = 0;
        std::memcpy (&bits, &value, sizeof (bits));
        return bits;
    }

    static float bitsToFloat (std::uint32_t bits) noexcept
    {
        float value = 0.0f;
        std::memcpy (&value, &bits, sizeof (value));
        return value;
    }

    static CrowdVoiceBusOptions sanitiseOptions (CrowdVoiceBusOptions input) noexcept
    {
        input.sampleRate = input.sampleRate > 0.0 ? input.sampleRate : 48000.0;
        input.maxBlockSize = std::clamp (input.maxBlockSize, 1, 65536);
        input.loudnessBudgetDb = std::clamp (input.loudnessBudgetDb, -144.0f, 0.0f);
        input.peakCeilingDb = std::clamp (input.peakCeilingDb, -144.0f, 0.0f);
        input.voicePriorityDb = std::clamp (input.voicePriorityDb, -48.0f, 24.0f);
        input.ambienceDuckDb = std::clamp (input.ambienceDuckDb, 0.0f, 96.0f);
        input.releaseMs = std::max (0.0f, input.releaseMs);
        input.sourceGainSmoothingMs = std::max (0.0f, input.sourceGainSmoothingMs);
        return input;
    }

    static float decibelsToGain (float decibels) noexcept
    {
        return decibels <= -144.0f ? 0.0f
                                   : std::pow (10.0f, decibels * 0.05f);
    }

    static float gainToDecibels (float gain) noexcept
    {
        return gain > 1.0e-12f ? 20.0f * std::log10 (gain) : -144.0f;
    }

    static float computeGainForRms (float rms, float budget) noexcept
    {
        return rms > budget && rms > 1.0e-12f ? budget / rms : 1.0f;
    }

    static float computeGainForPeak (float peak, float ceiling) noexcept
    {
        return peak > ceiling && peak > 1.0e-12f ? ceiling / peak : 1.0f;
    }

    static double energyToRmsDb (double energy, std::uint64_t samples) noexcept
    {
        if (samples == 0 || energy <= 0.0)
            return -std::numeric_limits<double>::infinity();

        return 10.0 * std::log10 (energy / static_cast<double> (samples));
    }

    static bool isValidSourceId (int sourceId) noexcept
    {
        return sourceId >= 0 && sourceId < maxSources;
    }

    static void updateMaximum (std::atomic<float>& destination, float candidate) noexcept
    {
        auto current = destination.load (std::memory_order_relaxed);

        while (candidate > current
               && ! destination.compare_exchange_weak (current,
                                                        candidate,
                                                        std::memory_order_relaxed,
                                                        std::memory_order_relaxed))
        {
        }
    }

    void resetDspState() noexcept
    {
        currentBusGain = 1.0f;
        blockIndex = 0;
        renderedSampleCount = 0;

        latestBlockIndex.store (0, std::memory_order_relaxed);
        latestRenderedSamples.store (0, std::memory_order_relaxed);
        latestActiveSources.store (0, std::memory_order_relaxed);
        latestActiveVoiceSources.store (0, std::memory_order_relaxed);
        latestInputRmsDb.store (-std::numeric_limits<float>::infinity(), std::memory_order_relaxed);
        latestOutputRmsDb.store (-std::numeric_limits<float>::infinity(), std::memory_order_relaxed);
        latestInputPeak.store (0.0f, std::memory_order_relaxed);
        latestOutputPeak.store (0.0f, std::memory_order_relaxed);
        latestBusGainDb.store (0.0f, std::memory_order_relaxed);
        latestPeakLimiterGainDb.store (0.0f, std::memory_order_relaxed);
        latestClippedSamples.store (0, std::memory_order_relaxed);
        latestBudgetEngaged.store (false, std::memory_order_relaxed);
        latestPeakLimiterEngaged.store (false, std::memory_order_relaxed);
        blocksProcessed.store (0, std::memory_order_relaxed);
        totalRenderedSamples.store (0, std::memory_order_relaxed);
        budgetEngagedBlocks.store (0, std::memory_order_relaxed);
        peakLimiterBlocks.store (0, std::memory_order_relaxed);
        totalClippedSamples.store (0, std::memory_order_relaxed);
        rejectedConcurrentBlocks.store (0, std::memory_order_relaxed);
        rejectedOversizeBlocks.store (0, std::memory_order_relaxed);
        maximumInputPeak.store (0.0f, std::memory_order_relaxed);
        maximumOutputPeak.store (0.0f, std::memory_order_relaxed);
        inputEnergyAccumulator.store (0.0, std::memory_order_relaxed);
        outputEnergyAccumulator.store (0.0, std::memory_order_relaxed);
        measuredSampleAccumulator.store (0, std::memory_order_relaxed);
    }

    //==============================================================================
    CrowdVoiceBusOptions options;
    double sampleRate = 48000.0;
    int maxBlockSize = 0;
    float releaseCoefficient = 1.0f;
    float maximumSourceGainChange = 1.0f;
    float currentBusGain = 1.0f;

    std::vector<float> mixBuffer;
    std::array<SourceSlot, maxSources> sourceSlots;
    std::array<ActiveSource, maxSources> activeSources;

    std::atomic<bool> renderInProgress { false };
    std::uint64_t blockIndex = 0;
    std::uint64_t renderedSampleCount = 0;

    std::atomic<std::uint64_t> latestBlockIndex { 0 };
    std::atomic<std::uint64_t> latestRenderedSamples { 0 };
    std::atomic<int> latestActiveSources { 0 };
    std::atomic<int> latestActiveVoiceSources { 0 };
    std::atomic<float> latestInputRmsDb { -std::numeric_limits<float>::infinity() };
    std::atomic<float> latestOutputRmsDb { -std::numeric_limits<float>::infinity() };
    std::atomic<float> latestInputPeak { 0.0f };
    std::atomic<float> latestOutputPeak { 0.0f };
    std::atomic<float> latestBusGainDb { 0.0f };
    std::atomic<float> latestPeakLimiterGainDb { 0.0f };
    std::atomic<std::uint32_t> latestClippedSamples { 0 };
    std::atomic<bool> latestBudgetEngaged { false };
    std::atomic<bool> latestPeakLimiterEngaged { false };

    std::atomic<std::uint64_t> blocksProcessed { 0 };
    std::atomic<std::uint64_t> totalRenderedSamples { 0 };
    std::atomic<std::uint64_t> budgetEngagedBlocks { 0 };
    std::atomic<std::uint64_t> peakLimiterBlocks { 0 };
    std::atomic<std::uint64_t> totalClippedSamples { 0 };
    std::atomic<std::uint64_t> rejectedConcurrentBlocks { 0 };
    std::atomic<std::uint64_t> rejectedOversizeBlocks { 0 };
    std::atomic<float> maximumInputPeak { 0.0f };
    std::atomic<float> maximumOutputPeak { 0.0f };
    std::atomic<double> inputEnergyAccumulator { 0.0 };
    std::atomic<double> outputEnergyAccumulator { 0.0 };
    std::atomic<std::uint64_t> measuredSampleAccumulator { 0 };
};

} // namespace juce
