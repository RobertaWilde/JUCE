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
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace juce::dsp
{

//==============================================================================
/**
    Phase-risk control for stereo expansion (M/S width widening).

    A stereo expander boosts the side (difference) signal. When a block contains
    anti-correlated or phase-inverted material, that boost makes the mono fold
    `(L + R) / 2` cancel, which is exactly the "vocals disappear on a phone
    speaker" failure mode.

    For every block the guard performs the following judgement *before* any
    samples are written:

      1. Measure the Pearson left/right correlation of the block.
      2. Map the correlation to an allowed expansion factor, shaped by the
         requested expansion amount (higher requests get stricter protection).
      3. Apply a mono fold-down budget: predict the intrinsic fold loss of the
         planned output from the block moments and cap the side boost so the
         budget is respected.

    The block is then rendered with a sum-preserving M/S widening matrix
    (`L' = M + b*S`, `R' = M - b*S`, with `M = (L+R)/2`, `S = (L-R)/2`).
    After rendering, the mono fold is verified: the measured fold loss is
    recorded and, if the processing attenuated the input mono fold beyond the
    regression limit, the block is rolled back to dry and the event is counted.

    Every block produces a @ref StereoExpansionBlockRecord containing the
    block index, the left/right correlation, the requested/applied expansion
    amount and the fold loss. A bounded rolling history and aggregate
    @ref StereoExpansionRiskStatistics are maintained.

    The numeric core only uses the standard library, so the header can be
    compiled standalone (for tests/benchmarks) as well as through the JUCE
    module header, where `AudioBlock` / `ProcessContextReplacing` overloads are
    exposed.

    @tags{DSP}
*/
template <typename SampleType>
class StereoExpansionGuard
{
public:
    //==============================================================================
    /** Risk verdict assigned to a block by the pre-processing judgement. */
    enum class Risk : std::uint8_t
    {
        safe     = 0, //!< Correlated material: the requested expansion is allowed.
        caution  = 1, //!< Reduced correlation: expansion was adaptively attenuated.
        high     = 2, //!< Anti-correlated material: expansion was heavily clamped.
        critical = 3  //!< Near-complete phase inversion: expansion forced to bypass.
    };

    /** Per-block status flags recorded in @ref StereoExpansionBlockRecord::flags. */
    enum class BlockFlag : std::uint32_t
    {
        none                   = 0u,
        silent                 = 1u << 0, //!< Both channels are below the silence threshold.
        monoInput              = 1u << 1, //!< Left and right are (near) identical.
        phaseInverted          = 1u << 2, //!< Correlation is at or below the critical threshold.
        antiCorrelated         = 1u << 3, //!< Correlation is below the risk threshold.
        decorrelated           = 1u << 4, //!< |correlation| is inside the decorrelation band.
        expansionRequestedZero  = 1u << 5, //!< The user requested zero expansion.
        expansionClamped       = 1u << 6, //!< The applied amount was reduced below the request.
        foldGuardTripped       = 1u << 7, //!< Post-render fold verification forced a rollback.
        deliveredDry           = 1u << 8  //!< The block was delivered untouched (bypass).
    };

    //==============================================================================
    /** Tunable thresholds and limits for the risk controller. */
    struct Config
    {
        /** Side-channel gain `b` reached when the expansion amount is 1.0.
            `b = 1 + amount * (maxSideBoost - 1)`; 2.0 is the classic 2x width. */
        double maxSideBoost = 2.0;

        /** Correlation at/above which the full requested expansion is allowed. */
        double correlationSafe = 0.3;

        /** Correlation at/below which the correlation law clamps expansion to bypass. */
        double correlationRisk = -0.5;

        /** Correlation at/below which a block is flagged as critical phase inversion. */
        double criticalCorrelation = -0.9;

        /** Half-width of the |r| band flagged as decorrelated. */
        double decorrelationBand = 0.05;

        /** Correlation at/above which a block is classified as mono input. */
        double monoCorrelation = 0.999;

        /** Blocks whose channel RMS is below this are treated as silence. */
        double silenceRmsThreshold = 1.0e-5;

        /** Maximum allowed intrinsic mono fold-down loss of the widened output (dB).
            This budget is enforced *before* rendering by capping the side boost. */
        double foldLossLimitDb = 8.0;

        /** Maximum processing-introduced attenuation of the input mono fold (dB)
            tolerated by the post-render verification before rolling the block back. */
        double foldRegressionLimitDb = 1.0;

        /** Enables correlation/amount adaptive clamping. */
        bool adaptiveEnabled = true;

        /** Enables the pre-processing fold budget and post-render verification/rollback. */
        bool foldGuardEnabled = true;

        /** Number of block records retained in the rolling history (clamped to >= 1). */
        std::uint32_t historyCapacity = 256;
    };

    //==============================================================================
    /** The required per-block audit record: block id, L/R correlation, expansion
        amount and fold loss, plus the verdict and supporting measurements. */
    struct BlockRecord
    {
        /** Monotonic block sequence number, starting at 1. */
        std::uint64_t blockIndex = 0;

        /** Pearson correlation of the left and right channels in [-1, 1]. */
        double correlation = 1.0;

        /** Expansion amount requested at the start of the block, in [0, 1]. */
        double requestedExpansion = 0.0;

        /** Expansion amount actually applied after risk control, in [0, 1]. */
        double appliedExpansion = 0.0;

        /** Verified mono fold-down loss of the delivered block in dB (>= 0).
            This is `10*log10(mean(L^2+R^2)/2 / mean(((L+R)/2)^2))`; 0 dB means
            the block folds to mono without level loss, large values indicate
            phase cancellation. Perfect cancellation is capped at @ref kFoldLossCapDb. */
        double foldLossDb = 0.0;

        /** Processing-introduced mono fold regression vs the input mono RMS (dB).
            Positive values mean the expansion attenuated the mono fold. */
        double foldRegressionDb = 0.0;

        /** Fold loss predicted by the pre-processing judgement for the planned boost. */
        double predictedFoldLossDb = 0.0;

        double inputMonoRms = 0.0;
        double outputMonoRms = 0.0;
        double inputLeftRms = 0.0;
        double inputRightRms = 0.0;

        /** Pre-processing risk verdict. */
        Risk risk = Risk::safe;

        /** Bitwise combination of @ref BlockFlag values. */
        std::uint32_t flags = 0;

        /** True when the post-render fold verification rolled the block back to dry. */
        bool foldGuardRolledBack = false;
    };

    //==============================================================================
    /** Aggregate risk statistics accumulated over processed blocks. */
    struct RiskStatistics
    {
        std::uint64_t blocksProcessed = 0;
        std::uint64_t safeBlocks = 0;
        std::uint64_t cautionBlocks = 0;
        std::uint64_t highRiskBlocks = 0;
        std::uint64_t criticalBlocks = 0;
        std::uint64_t monoInputBlocks = 0;
        std::uint64_t phaseInvertedBlocks = 0;
        std::uint64_t decorrelatedBlocks = 0;
        std::uint64_t expansionZeroBlocks = 0;
        std::uint64_t clampBlocks = 0;
        std::uint64_t foldGuardTrippedBlocks = 0;
        std::uint64_t dryBlocks = 0;

        double correlationSum = 0.0;
        double correlationMin = 1.0;
        double correlationMax = -1.0;
        double appliedExpansionSum = 0.0;
        double foldLossSumDb = 0.0;
        double foldLossMaxDb = 0.0;

        /** Clears all counters and extrema. */
        void reset() noexcept { *this = RiskStatistics{}; }

        double averageCorrelation() const noexcept
        {
            return blocksProcessed == 0 ? 1.0 : correlationSum / static_cast<double> (blocksProcessed);
        }

        double averageAppliedExpansion() const noexcept
        {
            return blocksProcessed == 0 ? 0.0 : appliedExpansionSum / static_cast<double> (blocksProcessed);
        }

        double averageFoldLossDb() const noexcept
        {
            return blocksProcessed == 0 ? 0.0 : foldLossSumDb / static_cast<double> (blocksProcessed);
        }

        /** The worst risk level seen so far. */
        Risk worstRisk() const noexcept
        {
            if (criticalBlocks > 0) return Risk::critical;
            if (highRiskBlocks > 0) return Risk::high;
            if (cautionBlocks > 0) return Risk::caution;
            return Risk::safe;
        }

        /** Incorporates one block record. */
        void add (const BlockRecord& record) noexcept
        {
            ++blocksProcessed;

            switch (record.risk)
            {
                case Risk::safe:     ++safeBlocks;     break;
                case Risk::caution:  ++cautionBlocks;  break;
                case Risk::high:     ++highRiskBlocks; break;
                case Risk::critical: ++criticalBlocks; break;
            }

            if (hasFlag (record.flags, BlockFlag::monoInput))             ++monoInputBlocks;
            if (hasFlag (record.flags, BlockFlag::phaseInverted))        ++phaseInvertedBlocks;
            if (hasFlag (record.flags, BlockFlag::decorrelated))          ++decorrelatedBlocks;
            if (hasFlag (record.flags, BlockFlag::expansionRequestedZero)) ++expansionZeroBlocks;
            if (hasFlag (record.flags, BlockFlag::expansionClamped))     ++clampBlocks;
            if (hasFlag (record.flags, BlockFlag::foldGuardTripped))      ++foldGuardTrippedBlocks;
            if (hasFlag (record.flags, BlockFlag::deliveredDry))          ++dryBlocks;

            correlationSum += record.correlation;
            correlationMin = std::min (correlationMin, record.correlation);
            correlationMax = std::max (correlationMax, record.correlation);
            appliedExpansionSum += record.appliedExpansion;
            foldLossSumDb += record.foldLossDb;
            foldLossMaxDb = std::max (foldLossMaxDb, record.foldLossDb);
        }
    };

    //==============================================================================
    /** Raw measurements derived from one input block. */
    struct Analysis
    {
        double correlation = 1.0;
        double monoRms = 0.0;   //!< RMS of (L + R) / 2.
        double leftRms = 0.0;
        double rightRms = 0.0;
        double monoPower = 0.0;  //!< Mean square of (L + R) / 2.
        double sidePower = 0.0;   //!< Mean square of (L - R) / 2.
        bool silent = false;
    };

    /** The pre-processing verdict for one block. */
    struct Decision
    {
        double requested = 0.0;
        double applied = 0.0;
        double sideBoost = 1.0;
        double predictedFoldLossDb = 0.0;
        Risk risk = Risk::safe;
        std::uint32_t flags = 0;
        bool dry = true;
    };

    //==============================================================================
    /** dB value used for "infinite" fold cancellation (e.g. perfect inversion). */
    static constexpr double kFoldLossCapDb = 120.0;

    /** Returns true if `flags` contains `flag`. */
    static bool hasFlag (std::uint32_t flags, BlockFlag flag) noexcept
    {
        return (flags & static_cast<std::uint32_t> (flag)) != 0;
    }

    /** Returns `flags` with `flag` added. */
    static std::uint32_t withFlag (std::uint32_t flags, BlockFlag flag) noexcept
    {
        return flags | static_cast<std::uint32_t> (flag);
    }

    //==============================================================================
    StereoExpansionGuard()
    {
        history.resize (config.historyCapacity);
    }

    explicit StereoExpansionGuard (const Config& newConfig)
        : config (newConfig)
    {
        history.resize (effectiveCapacity (config.historyCapacity));
    }

    //==============================================================================
    /** Replaces the configuration. Call before processing starts (the audio
        thread reads the configuration while processing). */
    void setConfig (const Config& newConfig)
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        config = newConfig;
        history.assign (effectiveCapacity (config.historyCapacity), BlockRecord{});
        historyHead = 0;
        historyCount = 0;
    }

    /** Returns the current configuration. */
    const Config& getConfig() const noexcept { return config; }

    /** Sets the user expansion amount in [0, 1]. Thread-safe (atomic); 0 means
        the expansion is fully bypassed. */
    void setExpansionAmount (SampleType newAmount) noexcept
    {
        expansionAmount.store (std::clamp (static_cast<double> (newAmount), 0.0, 1.0),
                               std::memory_order_relaxed);
    }

    /** Returns the current user expansion amount. */
    SampleType getExpansionAmount() const noexcept
    {
        return static_cast<SampleType> (expansionAmount.load (std::memory_order_relaxed));
    }

    //==============================================================================
    /** Initialises the guard for the given sample rate (the algorithm itself is
        block based and sample-rate independent). */
    void prepare (double sampleRateHz, std::uint32_t /*maximumBlockSize*/ = 0)
    {
        sampleRate = sampleRateHz;
        reset();
    }

    /** Clears the block counter, statistics and history. The expansion amount
        is a user parameter and is left unchanged. */
    void reset()
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        blockCounter = 0;
        statistics.reset();
        lastRecord = BlockRecord{};
        historyHead = 0;
        historyCount = 0;
        std::fill (history.begin(), history.end(), BlockRecord{});
    }

    //==============================================================================
    /** Analyses a stereo block: Pearson correlation plus the moments needed for
        the fold budget. This is the detection step of the pre-processing judgement. */
    static Analysis analyseBlock (const SampleType* left,
                                 const SampleType* right,
                                 std::size_t numSamples,
                                 const Config& cfg) noexcept
    {
        Analysis analysis;

        if (left == nullptr || right == nullptr || numSamples == 0)
            return analysis;

        double sumL = 0.0, sumR = 0.0;
        double sumLL = 0.0, sumRR = 0.0, sumLR = 0.0;

        for (std::size_t i = 0; i < numSamples; ++i)
        {
            const double l = static_cast<double> (left[i]);
            const double r = static_cast<double> (right[i]);
            sumL += l;
            sumR += r;
            sumLL += l * l;
            sumRR += r * r;
            sumLR += l * r;
        }

        const double invN = 1.0 / static_cast<double> (numSamples);
        const double meanL = sumL * invN;
        const double meanR = sumR * invN;

        analysis.leftRms = std::sqrt (std::max (sumLL * invN, 0.0));
        analysis.rightRms = std::sqrt (std::max (sumRR * invN, 0.0));
        analysis.monoPower = std::max (0.0, (sumLL + sumRR + 2.0 * sumLR) * 0.25 * invN);
        analysis.sidePower = std::max (0.0, (sumLL + sumRR - 2.0 * sumLR) * 0.25 * invN);
        analysis.monoRms = std::sqrt (analysis.monoPower);
        analysis.silent = analysis.leftRms < cfg.silenceRmsThreshold
                       && analysis.rightRms < cfg.silenceRmsThreshold;

        const double varianceL = std::max (0.0, sumLL - sumL * sumL * invN);
        const double varianceR = std::max (0.0, sumRR - sumR * sumR * invN);
        const double covariance = sumLR - sumL * sumR * invN;
        const double denominator = std::sqrt (varianceL * varianceR);

        if (denominator > 1.0e-20)
        {
            analysis.correlation = std::clamp (covariance / denominator, -1.0, 1.0);
        }
        else
        {
            // Constant / near-silent blocks make Pearson correlation undefined;
            // classify them by the polarity of their DC level.
            if (analysis.silent)
                analysis.correlation = 1.0;
            else if (meanL * meanR < 0.0)
                analysis.correlation = -1.0;
            else
                analysis.correlation = 1.0;
        }

        return analysis;
    }

    /** Runs the pre-processing judgement: correlation-adaptive amount shaping
        plus the mono fold budget. No audio is touched. */
    static Decision decideBlock (const Analysis& analysis,
                                 double requestedAmount,
                                 const Config& cfg) noexcept
    {
        Decision decision;
        decision.requested = std::clamp (requestedAmount, 0.0, 1.0);
        const double correlation = analysis.correlation;
        std::uint32_t flags = 0;

        if (analysis.silent)                              flags = withFlag (flags, BlockFlag::silent);
        if (correlation >= cfg.monoCorrelation)          flags = withFlag (flags, BlockFlag::monoInput);
        if (correlation <= cfg.criticalCorrelation)      flags = withFlag (flags, BlockFlag::phaseInverted);
        if (correlation < cfg.correlationRisk)           flags = withFlag (flags, BlockFlag::antiCorrelated);
        if (std::abs (correlation) <= cfg.decorrelationBand) flags = withFlag (flags, BlockFlag::decorrelated);
        if (decision.requested <= 0.0)                   flags = withFlag (flags, BlockFlag::expansionRequestedZero);

        if (correlation <= cfg.criticalCorrelation)
            decision.risk = Risk::critical;
        else if (correlation < cfg.correlationRisk)
            decision.risk = Risk::high;
        else if (correlation < cfg.correlationSafe && decision.requested > 0.0)
            decision.risk = Risk::caution;
        else
            decision.risk = Risk::safe;

        // Side boost corresponding to the raw requested amount.
        double sideBoost = 1.0 + decision.requested * (cfg.maxSideBoost - 1.0);
        bool clamped = false;

        // Correlation detection -> adaptive expansion. The smoothstep allowance
        // keeps full width for correlated material and eases to bypass as the
        // correlation turns negative. The exponent additionally makes higher
        // requested amounts subject to stricter protection.
        if (cfg.adaptiveEnabled && decision.requested > 0.0)
        {
            const double span = cfg.correlationSafe - cfg.correlationRisk;
            double allowance = 1.0;

            if (span > 0.0)
            {
                const double t = std::clamp ((correlation - cfg.correlationRisk) / span, 0.0, 1.0);
                allowance = t * t * (3.0 - 2.0 * t);
            }
            else if (correlation < cfg.correlationSafe)
            {
                allowance = 0.0;
            }

            const double shapedAllowance = std::pow (allowance, 1.0 + 1.5 * decision.requested);
            const double correlationBoost = 1.0 + shapedAllowance * (sideBoost - 1.0);

            if (correlationBoost < sideBoost - 1.0e-12)
                clamped = true;

            sideBoost = correlationBoost;
        }

        // Mono fold-down budget, enforced before rendering. For the M/S matrix
        // the predicted intrinsic fold loss of the output is
        // 10*log10((monoPower + b^2 * sidePower) / monoPower).
        if (cfg.foldGuardEnabled && decision.requested > 0.0)
        {
            const double limitRatio = std::pow (10.0, cfg.foldLossLimitDb / 10.0);

            if (analysis.monoPower > 0.0 && analysis.sidePower > 0.0)
            {
                const double predictedRatio =
                    (analysis.monoPower + sideBoost * sideBoost * analysis.sidePower) / analysis.monoPower;

                if (predictedRatio > limitRatio)
                {
                    const double maxBoostForBudget =
                        std::sqrt ((limitRatio - 1.0) * analysis.monoPower / analysis.sidePower);
                    const double cappedBoost = std::max (1.0, std::min (sideBoost, maxBoostForBudget));

                    if (cappedBoost < sideBoost - 1.0e-12)
                    {
                        sideBoost = cappedBoost;
                        clamped = true;
                    }
                }
            }

            // A silent mono fold (perfect cancellation) means any side boost only
            // amplifies the cancelling component: force the dry path.
            if (analysis.monoPower <= 0.0 && sideBoost > 1.0)
            {
                sideBoost = 1.0;
                clamped = true;
            }
        }

        if (sideBoost <= 1.0 + 1.0e-12)
        {
            sideBoost = 1.0;
            decision.dry = true;
            flags = withFlag (flags, BlockFlag::deliveredDry);
        }
        else
        {
            decision.dry = false;
        }

        decision.applied = cfg.maxSideBoost > 1.0
                             ? std::clamp ((sideBoost - 1.0) / (cfg.maxSideBoost - 1.0), 0.0, 1.0)
                             : 0.0;
        decision.sideBoost = sideBoost;
        decision.predictedFoldLossDb = predictedFoldLossDb (analysis, sideBoost);

        if (clamped && decision.requested > decision.applied + 1.0e-9)
            flags = withFlag (flags, BlockFlag::expansionClamped);

        decision.flags = flags;
        return decision;
    }

    /** Predicts the intrinsic mono fold loss (dB) of an M/S output rendered
        with the given side boost. */
    static double predictedFoldLossDb (const Analysis& analysis, double sideBoost) noexcept
    {
        if (analysis.monoPower <= 0.0)
            return kFoldLossCapDb;

        const double ratio =
            (analysis.monoPower + sideBoost * sideBoost * analysis.sidePower) / analysis.monoPower;

        return std::clamp (10.0 * std::log10 (std::max (ratio, 1.0)), 0.0, kFoldLossCapDb);
    }

    //==============================================================================
    /** Pre-processing judgement only: returns the record that would be logged
        for the block without writing any audio. `foldLossDb` carries the
        predicted fold loss in this case. */
    BlockRecord evaluateBlock (const SampleType* left,
                               const SampleType* right,
                               std::size_t numSamples) const
    {
        BlockRecord record;
        record.blockIndex = blockCounter + 1;
        const double requested = expansionAmount.load (std::memory_order_relaxed);
        const Analysis analysis = analyseBlock (left, right, numSamples, config);
        const Decision decision = decideBlock (analysis, requested, config);
        fillRecordFromDecision (record, analysis, decision);
        record.foldLossDb = decision.predictedFoldLossDb;
        return record;
    }

    //==============================================================================
    /** Processes one stereo block through the full risk-controlled chain and
        returns its audit record.

        The input and output pointers may alias per channel (in-place); the dry
        path skips writing entirely. For the fold-guard rollback path to restore
        the original samples after a faulty virtual render, use non-aliasing
        input/output buffers (the built-in renderer is sum-preserving and never
        triggers the rollback). */
    BlockRecord processBlock (const SampleType* leftIn,
                               const SampleType* rightIn,
                               SampleType* leftOut,
                               SampleType* rightOut,
                               std::size_t numSamples)
    {
        BlockRecord record;
        record.blockIndex = ++blockCounter;

        const double requested = expansionAmount.load (std::memory_order_relaxed);
        const Analysis analysis = analyseBlock (leftIn, rightIn, numSamples, config);
        const Decision decision = decideBlock (analysis, requested, config);
        fillRecordFromDecision (record, analysis, decision);

        if (decision.dry)
        {
            copyChannel (leftIn, leftOut, numSamples);
            copyChannel (rightIn, rightOut, numSamples);
        }
        else
        {
            renderWideBlock (leftIn, rightIn, leftOut, rightOut, numSamples, decision.sideBoost);
        }

        FoldMeasurement fold = measureFold (leftOut, rightOut, numSamples, analysis.monoRms);
        record.foldLossDb = fold.balanceDb;
        record.foldRegressionDb = fold.regressionDb;
        record.outputMonoRms = fold.monoRms;

        // Post-render mono fold verification: a processing-introduced mono loss
        // beyond the limit means the block is not mono-safe; roll back to dry.
        if (config.foldGuardEnabled && fold.regressionDb > config.foldRegressionLimitDb)
        {
            copyChannel (leftIn, leftOut, numSamples);
            copyChannel (rightIn, rightOut, numSamples);

            const FoldMeasurement restored = measureFold (leftOut, rightOut, numSamples, analysis.monoRms);
            record.foldLossDb = restored.balanceDb;
            record.foldRegressionDb = restored.regressionDb;
            record.outputMonoRms = restored.monoRms;
            record.appliedExpansion = 0.0;
            record.flags = withFlag (record.flags, BlockFlag::foldGuardTripped);
            record.flags = withFlag (record.flags, BlockFlag::deliveredDry);
            record.foldGuardRolledBack = true;
        }

        {
            std::lock_guard<std::mutex> lock (stateMutex);
            lastRecord = record;
            statistics.add (record);
            pushHistoryLocked (record);
        }

        return record;
    }

    //==============================================================================
    /** Returns a copy of the latest block record (default-constructed before
        the first block). */
    BlockRecord getLastRecord() const
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        return lastRecord;
    }

    /** Returns a snapshot of the aggregate risk statistics. */
    RiskStatistics getStatistics() const
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        return statistics;
    }

    /** Returns the rolling block history, oldest first (up to the configured
        capacity). */
    std::vector<BlockRecord> getRecords() const
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        std::vector<BlockRecord> result;
        result.reserve (historyCount);

        const std::size_t start = (historyCount == history.size()) ? historyHead : 0;
        for (std::size_t i = 0; i < historyCount; ++i)
            result.push_back (history[(start + i) % history.size()]);

        return result;
    }

    /** Clears the aggregate statistics. */
    void clearStatistics()
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        statistics.reset();
    }

    /** Clears the rolling block history. */
    void clearHistory()
    {
        std::lock_guard<std::mutex> lock (stateMutex);
        historyHead = 0;
        historyCount = 0;
        std::fill (history.begin(), history.end(), BlockRecord{});
    }

    /** Returns the sample rate passed to prepare(). */
    double getSampleRate() const noexcept { return sampleRate; }

protected:
    //==============================================================================
    /** Renders the sum-preserving M/S widening matrix. Override in tests to
        inject a faulty renderer and exercise the fold-guard rollback. */
    virtual void renderWideBlock (const SampleType* leftIn,
                                  const SampleType* rightIn,
                                  SampleType* leftOut,
                                  SampleType* rightOut,
                                  std::size_t numSamples,
                                  double sideBoost) noexcept
    {
        const SampleType boost = static_cast<SampleType> (sideBoost);
        const SampleType half = static_cast<SampleType> (0.5);

        for (std::size_t i = 0; i < numSamples; ++i)
        {
            const SampleType l = leftIn[i];
            const SampleType r = rightIn[i];
            const SampleType mid = (l + r) * half;
            const SampleType side = (l - r) * half;
            leftOut[i] = mid + boost * side;
            rightOut[i] = mid - boost * side;
        }
    }

private:
    //==============================================================================
    struct FoldMeasurement
    {
        double monoRms = 0.0;
        double balanceDb = 0.0;
        double regressionDb = 0.0;
    };

    static std::uint32_t effectiveCapacity (std::uint32_t requested) noexcept
    {
        return std::max<std::uint32_t> (1u, requested);
    }

    static void copyChannel (const SampleType* source, SampleType* destination, std::size_t numSamples) noexcept
    {
        if (source != destination)
            std::copy (source, source + numSamples, destination);
    }

    static FoldMeasurement measureFold (const SampleType* left,
                                        const SampleType* right,
                                        std::size_t numSamples,
                                        double inputMonoRms) noexcept
    {
        FoldMeasurement measurement;

        if (left == nullptr || right == nullptr || numSamples == 0)
            return measurement;

        double monoSquareSum = 0.0;
        double channelSquareSum = 0.0;

        for (std::size_t i = 0; i < numSamples; ++i)
        {
            const double l = static_cast<double> (left[i]);
            const double r = static_cast<double> (right[i]);
            const double mono = (l + r) * 0.5;
            monoSquareSum += mono * mono;
            channelSquareSum += l * l + r * r;
        }

        const double invN = 1.0 / static_cast<double> (numSamples);
        const double monoPower = std::max (0.0, monoSquareSum * invN);
        const double channelPower = std::max (0.0, channelSquareSum * 0.5 * invN);
        measurement.monoRms = std::sqrt (monoPower);

        measurement.balanceDb = monoPower > 0.0
                                 ? std::clamp (10.0 * std::log10 (channelPower / monoPower), 0.0, kFoldLossCapDb)
                                 : kFoldLossCapDb;

        if (inputMonoRms > 1.0e-18)
        {
            const double outputMonoFloor = std::max (measurement.monoRms, 1.0e-18);
            measurement.regressionDb =
                std::clamp (20.0 * std::log10 (inputMonoRms / outputMonoFloor),
                            -kFoldLossCapDb, kFoldLossCapDb);
        }
        else
        {
            measurement.regressionDb = measurement.monoRms > 1.0e-18 ? -kFoldLossCapDb : 0.0;
        }

        return measurement;
    }

    static void fillRecordFromDecision (BlockRecord& record,
                                       const Analysis& analysis,
                                       const Decision& decision) noexcept
    {
        record.correlation = analysis.correlation;
        record.requestedExpansion = decision.requested;
        record.appliedExpansion = decision.applied;
        record.predictedFoldLossDb = decision.predictedFoldLossDb;
        record.risk = decision.risk;
        record.flags = decision.flags;
        record.inputMonoRms = analysis.monoRms;
        record.inputLeftRms = analysis.leftRms;
        record.inputRightRms = analysis.rightRms;
    }

    void pushHistoryLocked (const BlockRecord& record)
    {
        if (history.empty())
            history.resize (effectiveCapacity (config.historyCapacity));

        history[historyHead] = record;
        historyHead = (historyHead + 1) % history.size();
        historyCount = std::min (historyCount + 1, history.size());
    }

    //==============================================================================
    Config config;
    std::atomic<float> expansionAmount { 0.5f };
    double sampleRate = 44100.0;

    mutable std::mutex stateMutex;
    std::vector<BlockRecord> history;
    std::size_t historyHead = 0;
    std::size_t historyCount = 0;
    std::uint64_t blockCounter = 0;
    RiskStatistics statistics;
    BlockRecord lastRecord;

    //==============================================================================
public:
#if defined(JUCE_DSP_H_INCLUDED)
    /** Prepares the guard for a JUCE processing specification. */
    void prepare (const ProcessSpec& spec)
    {
        prepare (static_cast<double> (spec.sampleRate),
                 static_cast<std::uint32_t> (spec.maximumBlockSize));
    }

    /** Processes an in-place stereo @ref AudioBlock and returns its record. */
    BlockRecord process (AudioBlock<SampleType> block)
    {
        jassert (block.getNumChannels() >= 2);

        const auto numSamples = static_cast<std::size_t> (block.getNumSamples());
        return processBlock (block.getChannelPointer (0),
                             block.getChannelPointer (1),
                             block.getChannelPointer (0),
                             block.getChannelPointer (1),
                             numSamples);
    }

    /** Processes a replacing JUCE process context (drop-in ProcessorChain item). */
    void process (const ProcessContextReplacing<SampleType>& context)
    {
        process (context.getOutputBlock());
    }
#endif
};

} // namespace juce::dsp
