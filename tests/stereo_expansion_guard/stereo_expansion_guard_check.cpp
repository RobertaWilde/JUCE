// Standalone correctness + performance check for
// modules/juce_dsp/processors/juce_StereoExpansionGuard.h
//
// Build (no JUCE build required, the guard core is standard C++17):
// g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic
//     tests/stereo_expansion_guard/stereo_expansion_guard_check.cpp
//     -o /tmp/stereo_expansion_guard_check
// /tmp/stereo_expansion_guard_check

#include "../../modules/juce_dsp/processors/juce_StereoExpansionGuard.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
using Guard = juce::dsp::StereoExpansionGuard<float>;
using Record = Guard::BlockRecord;

constexpr int kBlockSize = 128;
constexpr float kTwoPi = 6.2831853071795864769f;

int g_failures = 0;
int g_checks = 0;

void check (bool condition, const std::string& description)
{
    ++g_checks;
    if (condition)
    {
        std::printf ("  PASS  %s\n", description.c_str());
    }
    else
    {
        ++g_failures;
        std::printf ("  FAIL  %s\n", description.c_str());
    }
}

bool approx (double actual, double expected, double tolerance)
{
    return std::abs (actual - expected) <= tolerance;
}

float tone (int sample, int cycles, float amplitude)
{
    return amplitude * std::sin (kTwoPi * static_cast<float> (cycles)
                                 * static_cast<float> (sample) / static_cast<float> (kBlockSize));
}

std::vector<float> makeTone (int cycles, float amplitude)
{
    std::vector<float> buffer (kBlockSize);
    for (int i = 0; i < kBlockSize; ++i)
        buffer[static_cast<std::size_t> (i)] = tone (i, cycles, amplitude);
    return buffer;
}

// Faulty renderer that flips the right channel after widening, injecting a
// mono-fold cancellation that the verification gate must roll back.
class FaultyGuard final : public Guard
{
protected:
    void renderWideBlock (const float* leftIn, const float* rightIn,
                          float* leftOut, float* rightOut,
                          std::size_t numSamples, double sideBoost) noexcept override
    {
        Guard::renderWideBlock (leftIn, rightIn, leftOut, rightOut, numSamples, sideBoost);
        for (std::size_t i = 0; i < numSamples; ++i)
            rightOut[i] = -rightOut[i];
    }
};

struct TimingStats
{
    double meanNs = 0.0;
    double p99Ns = 0.0;
    double maxNs = 0.0;
};

TimingStats benchmark (Guard& guard, const std::vector<float>& left, const std::vector<float>& right,
                       int warmup, int iterations)
{
    std::vector<float> outLeft (kBlockSize), outRight (kBlockSize);

    for (int i = 0; i < warmup; ++i)
        guard.processBlock (left.data(), right.data(), outLeft.data(), outRight.data(), kBlockSize);

    std::vector<double> latencies;
    latencies.reserve (static_cast<std::size_t> (iterations));

    for (int i = 0; i < iterations; ++i)
    {
        const auto start = std::chrono::steady_clock::now();
        guard.processBlock (left.data(), right.data(), outLeft.data(), outRight.data(), kBlockSize);
        const auto end = std::chrono::steady_clock::now();
        latencies.push_back (std::chrono::duration<double, std::nano> (end - start).count());
    }

    double sum = 0.0;
    double maximum = 0.0;
    for (double latency : latencies)
    {
        sum += latency;
        maximum = std::max (maximum, latency);
    }
    std::sort (latencies.begin(), latencies.end());

    TimingStats stats;
    stats.meanNs = sum / static_cast<double> (iterations);
    stats.maxNs = maximum;
    stats.p99Ns = latencies[static_cast<std::size_t> (iterations * 99 / 100)];
    return stats;
}

void testFullyInverted()
{
    std::printf ("\n[edge] fully inverted phase (R = -L)\n");
    auto left = makeTone (3, 0.5f);
    auto right = left;
    for (float& sample : right) sample = -sample;
    std::vector<float> outLeft (kBlockSize, 0.0f), outRight (kBlockSize, 0.0f);

    Guard guard;
    guard.setExpansionAmount (1.0f);

    const Record planned = guard.evaluateBlock (left.data(), right.data(), kBlockSize);
    check (planned.risk == Guard::Risk::critical, "pre-processing verdict is critical");
    check (Guard::hasFlag (planned.flags, Guard::BlockFlag::phaseInverted), "phaseInverted flag set");
    check (approx (planned.correlation, -1.0, 1.0e-4), "correlation == -1");
    check (approx (planned.appliedExpansion, 0.0, 1.0e-12), "planned expansion clamped to 0");

    const Record record = guard.processBlock (left.data(), right.data(),
                                              outLeft.data(), outRight.data(), kBlockSize);
    check (approx (record.correlation, -1.0, 1.0e-4), "record correlation ~ -1");
    check (record.risk == Guard::Risk::critical, "record risk critical");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::phaseInverted), "record phaseInverted");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::deliveredDry), "deliveredDry flag");
    check (approx (record.appliedExpansion, 0.0, 1.0e-12), "applied expansion == 0");
    check (record.foldLossDb >= 60.0, "fold loss capped high for cancellation");

    bool identical = true;
    for (int i = 0; i < kBlockSize; ++i)
        identical = identical && outLeft[i] == left[i] && outRight[i] == right[i];
    check (identical, "output is bit-identical to the inverted input");

    const auto stats = guard.getStatistics();
    check (stats.criticalBlocks == 1 && stats.phaseInvertedBlocks == 1 && stats.dryBlocks == 1,
           "statistics count critical/inverted/dry blocks");
}

void testMonoInput()
{
    std::printf ("\n[edge] mono input (L == R)\n");
    auto mono = makeTone (4, 0.4f);
    std::vector<float> outLeft (kBlockSize, 0.0f), outRight (kBlockSize, 0.0f);

    Guard guard;
    guard.setExpansionAmount (0.8f);
    const Record record = guard.processBlock (mono.data(), mono.data(),
                                              outLeft.data(), outRight.data(), kBlockSize);

    check (approx (record.correlation, 1.0, 1.0e-4), "correlation == +1");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::monoInput), "monoInput flag");
    check (record.risk == Guard::Risk::safe, "risk safe");
    check (approx (record.appliedExpansion, 0.8, 1.0e-6), "requested 0.8 preserved");
    check (approx (record.foldLossDb, 0.0, 0.01), "fold loss ~ 0 dB");
    check (approx (record.foldRegressionDb, 0.0, 0.01), "fold regression ~ 0 dB");

    bool matchesMono = true;
    for (int i = 0; i < kBlockSize; ++i)
        matchesMono = matchesMono
                      && std::abs (outLeft[i] - mono[i]) < 1.0e-6f
                      && std::abs (outRight[i] - mono[i]) < 1.0e-6f;
    check (matchesMono, "widened mono block stays equal to mono");
    check (guard.getStatistics().monoInputBlocks == 1, "monoInput statistics incremented");
}

void testZeroAmount()
{
    std::printf ("\n[edge] expansion amount = 0\n");
    auto left = makeTone (2, 0.4f);
    std::vector<float> right (kBlockSize);
    for (int i = 0; i < kBlockSize; ++i)
        right[static_cast<std::size_t> (i)] = 0.6f * left[i] + 0.4f * tone (i, 7, 0.4f);
    std::vector<float> outLeft (kBlockSize, 0.0f), outRight (kBlockSize, 0.0f);

    Guard guard;
    guard.setExpansionAmount (0.0f);
    const Record record = guard.processBlock (left.data(), right.data(),
                                              outLeft.data(), outRight.data(), kBlockSize);

    check (approx (record.requestedExpansion, 0.0, 1.0e-12), "requested amount recorded as 0");
    check (approx (record.appliedExpansion, 0.0, 1.0e-12), "applied amount == 0");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::expansionRequestedZero), "expansionRequestedZero flag");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::deliveredDry), "deliveredDry flag");
    check (record.correlation > 0.0, "correlation still measured and recorded");
    check (record.foldLossDb >= 0.0, "fold loss recorded");

    bool bitExact = true;
    for (int i = 0; i < kBlockSize; ++i)
        bitExact = bitExact && outLeft[i] == left[i] && outRight[i] == right[i];
    check (bitExact, "zero amount is a bit-exact bypass");
    check (guard.getStatistics().expansionZeroBlocks == 1, "zero-amount statistic incremented");
}

void testZeroCorrelation()
{
    std::printf ("\n[edge] correlation = 0 (orthogonal sine/cosine)\n");
    std::vector<float> left (kBlockSize), right (kBlockSize);
    for (int i = 0; i < kBlockSize; ++i)
    {
        const float angle = kTwoPi * static_cast<float> (i) / static_cast<float> (kBlockSize);
        left[i] = 0.5f * std::sin (angle);
        right[i] = 0.5f * std::cos (angle);
    }
    std::vector<float> outLeft (kBlockSize, 0.0f), outRight (kBlockSize, 0.0f);

    Guard guard;
    guard.setExpansionAmount (1.0f);
    const Record record = guard.processBlock (left.data(), right.data(),
                                              outLeft.data(), outRight.data(), kBlockSize);

    check (approx (record.correlation, 0.0, 1.0e-4), "measured correlation ~ 0");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::decorrelated), "decorrelated flag");
    check (record.risk == Guard::Risk::caution, "risk caution");
    check (record.appliedExpansion > 0.0 && record.appliedExpansion < 1.0,
           "adaptive amount is reduced but non-zero");
    check (record.foldLossDb <= guard.getConfig().foldLossLimitDb + 1.0e-6,
           "fold loss within configured budget");
    check (approx (record.foldRegressionDb, 0.0, 0.01), "no mono fold regression");

    double inputMonoSq = 0.0, outputMonoSq = 0.0;
    double inputSideSq = 0.0, outputSideSq = 0.0;
    for (int i = 0; i < kBlockSize; ++i)
    {
        const double inMono = 0.5 * (left[i] + right[i]);
        const double outMono = 0.5 * (outLeft[i] + outRight[i]);
        inputMonoSq += inMono * inMono;
        outputMonoSq += outMono * outMono;
        const double inSide = 0.5 * (left[i] - right[i]);
        const double outSide = 0.5 * (outLeft[i] - outRight[i]);
        inputSideSq += inSide * inSide;
        outputSideSq += outSide * outSide;
    }
    check (approx (std::sqrt (outputMonoSq), std::sqrt (inputMonoSq), 1.0e-5),
           "mono fold energy preserved by M/S matrix");
    const double sideGain = std::sqrt (outputSideSq / inputSideSq);
    const double expectedBoost = 1.0 + record.appliedExpansion * (guard.getConfig().maxSideBoost - 1.0);
    check (approx (sideGain, expectedBoost, 2.0e-3), "rendered side gain matches applied expansion");
    check (outputSideSq > inputSideSq * 1.2, "side channel is actually widened");

    // Independent replication of the documented adaptive law.
    const auto& cfg = guard.getConfig();
    const double r = record.correlation;
    const double t = std::clamp ((r - cfg.correlationRisk) / (cfg.correlationSafe - cfg.correlationRisk), 0.0, 1.0);
    const double k = t * t * (3.0 - 2.0 * t);
    const double kEff = std::pow (k, 1.0 + 1.5 * 1.0);
    const double expectedApplied = kEff * (cfg.maxSideBoost - 1.0) / (cfg.maxSideBoost - 1.0);
    check (approx (record.appliedExpansion, expectedApplied, 1.0e-9), "applied amount matches adaptive law");
}

void testStatisticsAndHistory()
{
    std::printf ("\n[structure] records + risk statistics\n");
    Guard guard;
    guard.setExpansionAmount (1.0f);
    std::vector<float> l (kBlockSize), r (kBlockSize);
    std::vector<float> ol (kBlockSize), orr (kBlockSize);

    auto inverted = makeTone (3, 0.5f);
    l = inverted;
    r = inverted;
    for (float& sample : r) sample = -sample;
    guard.processBlock (l.data(), r.data(), ol.data(), orr.data(), kBlockSize);

    guard.setExpansionAmount (0.8f);
    auto mono = makeTone (4, 0.4f);
    l = mono;
    r = mono;
    guard.processBlock (l.data(), r.data(), ol.data(), orr.data(), kBlockSize);

    guard.setExpansionAmount (0.0f);
    for (int i = 0; i < kBlockSize; ++i)
    {
        const float angle = kTwoPi * static_cast<float> (i) / static_cast<float> (kBlockSize);
        l[i] = 0.5f * std::sin (angle);
        r[i] = 0.5f * std::cos (angle);
    }
    guard.processBlock (l.data(), r.data(), ol.data(), orr.data(), kBlockSize);

    guard.setExpansionAmount (1.0f);
    guard.processBlock (l.data(), r.data(), ol.data(), orr.data(), kBlockSize);

    const auto stats = guard.getStatistics();
    check (stats.blocksProcessed == 4, "four blocks counted");
    check (stats.criticalBlocks == 1, "one critical block");
    check (stats.monoInputBlocks == 1, "one mono block");
    check (stats.expansionZeroBlocks == 1, "one zero-amount block");
    check (stats.phaseInvertedBlocks == 1, "one inverted block");
    check (stats.decorrelatedBlocks == 2, "two zero-correlation blocks");
    check (stats.dryBlocks == 2, "two dry blocks");
    check (stats.clampBlocks == 2, "two clamped blocks");
    check (stats.correlationMin <= -0.99 && stats.correlationMax >= 0.99, "correlation extrema span [-1, 1]");
    check (stats.worstRisk() == Guard::Risk::critical, "worst risk is critical");

    const auto records = guard.getRecords();
    check (records.size() == 4, "history holds four records");
    bool structureOk = true;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        const auto& rec = records[i];
        structureOk = structureOk
                      && rec.blockIndex == i + 1
                      && rec.correlation >= -1.0 && rec.correlation <= 1.0
                      && rec.requestedExpansion >= 0.0 && rec.requestedExpansion <= 1.0
                      && rec.appliedExpansion >= 0.0 && rec.appliedExpansion <= 1.0
                      && rec.foldLossDb >= 0.0;
    }
    check (structureOk, "every record has block/correlation/expansion/fold-loss fields");

    // Ring capacity eviction.
    Guard smallRing (Guard::Config{});
    Guard::Config smallConfig;
    smallConfig.historyCapacity = 8;
    smallRing.setConfig (smallConfig);
    for (int i = 0; i < 20; ++i)
        smallRing.processBlock (l.data(), r.data(), ol.data(), orr.data(), kBlockSize);
    check (smallRing.getRecords().size() == 8, "rolling history caps at configured capacity");
    check (smallRing.getRecords().front().blockIndex == 13, "history keeps the newest blocks in order");
}

void testFoldRollback()
{
    std::printf ("\n[safety] fold verification rollback\n");
    FaultyGuard guard;
    guard.setExpansionAmount (1.0f);
    std::vector<float> left (kBlockSize), right (kBlockSize);
    std::vector<float> outLeft (kBlockSize, 0.0f), outRight (kBlockSize, 0.0f);
    for (int i = 0; i < kBlockSize; ++i)
    {
        const float x = tone (i, 3, 0.5f);
        left[i] = x;
        right[i] = 0.9f * x;
    }

    const Record record = guard.processBlock (left.data(), right.data(),
                                              outLeft.data(), outRight.data(), kBlockSize);
    check (record.foldGuardRolledBack, "rollback flag set");
    check (Guard::hasFlag (record.flags, Guard::BlockFlag::foldGuardTripped), "foldGuardTripped flag");
    check (guard.getStatistics().foldGuardTrippedBlocks == 1, "trip counted in statistics");

    bool restored = true;
    for (int i = 0; i < kBlockSize; ++i)
        restored = restored && outLeft[i] == left[i] && outRight[i] == right[i];
    check (restored, "rollback restores the dry input buffers");
}

void testRandomProperty()
{
    std::printf ("\n[property] random stereo blocks preserve mono fold\n");
    Guard guard;
    guard.setExpansionAmount (1.0f);
    std::vector<float> left (kBlockSize), right (kBlockSize);
    std::vector<float> outLeft (kBlockSize), outRight (kBlockSize);

    std::uint32_t seed = 0x12345678u;
    auto randomFloat = [&seed] () -> float
    {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float> (static_cast<int> (seed >> 8) & 0xFFFF) / 32768.0f - 1.0f;
    };

    bool allFoldPreserved = true;
    bool allWithinBudget = true;
    for (int block = 0; block < 200; ++block)
    {
        const float correlationBias = (static_cast<float> (block % 7) / 3.0f) - 1.0f; // -1..+1
        for (int i = 0; i < kBlockSize; ++i)
        {
            const float a = randomFloat();
            const float b = randomFloat();
            left[i] = 0.5f * a;
            right[i] = 0.5f * (correlationBias * a + (1.0f - std::abs (correlationBias)) * b);
        }
        const Record record = guard.processBlock (left.data(), right.data(),
                                                  outLeft.data(), outRight.data(), kBlockSize);
        double inMonoSq = 0.0, outMonoSq = 0.0;
        double inChannelSq = 0.0;
        for (int i = 0; i < kBlockSize; ++i)
        {
            const double inMono = 0.5 * (left[i] + right[i]);
            const double outMono = 0.5 * (outLeft[i] + outRight[i]);
            inMonoSq += inMono * inMono;
            outMonoSq += outMono * outMono;
            inChannelSq += static_cast<double> (left[i]) * left[i]
                         + static_cast<double> (right[i]) * right[i];
        }
        const double inRms = std::sqrt (inMonoSq);
        const double outRms = std::sqrt (outMonoSq);
        if (inRms > 1.0e-4 && std::abs (outRms - inRms) > 1.0e-4 * std::max (inRms, 1.0))
            allFoldPreserved = false;
        if (record.foldRegressionDb > guard.getConfig().foldRegressionLimitDb + 1.0e-6)
            allFoldPreserved = false;

        // The delivered fold loss may exceed the configured budget only when the
        // source block itself is already phase-hostile (e.g. perfect inversion,
        // where the controller correctly delivers dry and cannot restore a
        // non-existent mono component).
        const double inputFoldDb = inMonoSq > 0.0
                                     ? 10.0 * std::log10 ((inChannelSq * 0.5 / kBlockSize)
                                                          / (inMonoSq / kBlockSize))
                                     : Guard::kFoldLossCapDb;
        const double ceiling = std::max (guard.getConfig().foldLossLimitDb, inputFoldDb);
        if (record.foldLossDb > ceiling + 0.05)
            allWithinBudget = false;
    }
    check (allFoldPreserved, "all 200 random blocks preserve mono fold energy");
    check (allWithinBudget, "all delivered blocks stay within the fold-loss budget");
    check (guard.getStatistics().blocksProcessed == 200, "200 random blocks recorded");
}

void testPerformance()
{
    std::printf ("\n[performance] 128-sample block budget (0.1 ms)\n");
    Guard guard;
    guard.setExpansionAmount (1.0f);
    const auto left = makeTone (3, 0.5f);
    const auto right = makeTone (5, 0.4f);

    const TimingStats stats = benchmark (guard, left, right, 1000, 20000);
    std::printf ("  info   mean %.3f ns  p99 %.3f ns  max %.3f ns  (budget 100000 ns)\n",
                 stats.meanNs, stats.p99Ns, stats.maxNs);
    check (stats.meanNs < 100000.0, "mean block processing under 0.1 ms");
    check (stats.p99Ns < 100000.0, "p99 block latency under 0.1 ms");

    // Worst-case edge blocks (inverted -> dry copy + full record path) too.
    auto inverted = left;
    for (float& sample : inverted) sample = -sample;
    const TimingStats invertedStats = benchmark (guard, inverted, left, 200, 5000);
    std::printf ("  info   inverted mean %.3f ns  max %.3f ns\n", invertedStats.meanNs, invertedStats.maxNs);
    check (invertedStats.meanNs < 100000.0, "inverted block mean under 0.1 ms");
}
} // namespace

int main()
{
    std::printf ("StereoExpansionGuard standalone check (JUCE 9.0.7 tree)\n");
    testFullyInverted();
    testMonoInput();
    testZeroAmount();
    testZeroCorrelation();
    testStatisticsAndHistory();
    testFoldRollback();
    testRandomProperty();
    testPerformance();

    std::printf ("\n========================================\n");
    std::printf ("checks: %d passed, %d failed\n", g_checks - g_failures, g_failures);
    return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
