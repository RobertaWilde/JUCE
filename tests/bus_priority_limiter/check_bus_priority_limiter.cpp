#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <string>
#include <vector>

using namespace juce;

namespace
{

int failureCount = 0;

void check (bool condition, const std::string& message)
{
    if (condition)
    {
        std::cout << "PASS: " << message << '\n';
        return;
    }

    ++failureCount;
    std::cerr << "FAIL: " << message << '\n';
}

bool nearlyEqual (float actual, float expected, float tolerance = 1.0e-5f)
{
    return std::abs (actual - expected) <= tolerance;
}

void fillConstant (AudioBuffer<float>& buffer, float value)
{
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        float* pointer = buffer.getWritePointer (channel);
        std::fill (pointer, pointer + buffer.getNumSamples(), value);
    }
}

float peakMagnitude (const AudioBuffer<float>& buffer)
{
    float peak = 0.0f;

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        const float* pointer = buffer.getReadPointer (channel);
        for (int sample = 0; sample < buffer.getNumSamples(); ++sample)
            peak = std::max (peak, std::abs (pointer[sample]));
    }

    return peak;
}

BusPriorityLimiterOptions optionsAt (double sampleRate, float lookaheadMs, float ceilingDb = 0.0f)
{
    BusPriorityLimiterOptions options;
    options.sampleRate = sampleRate;
    options.maxBlockSize = 128;
    options.ceilingDb = ceilingDb;
    options.lookaheadMs = lookaheadMs;
    options.peakHoldMs = 0.0f;
    return options;
}

void checkAllFullScale()
{
    std::cout << "\n[all full-scale]\n";

    auto options = optionsAt (48000.0, 5.0f, -0.1f);
    options.peakHoldMs = 1000.0f;
    BusPriorityMixLimiter limiter (options);

    for (int channel = 0; channel < 64; ++channel)
        limiter.addBus (channel % 8, 0, 0.0f, { channel });

    AudioBuffer<float> input (64, 128);
    AudioBuffer<float> output (2, 128);
    fillConstant (input, 1.0f);

    const float ceiling = Decibels::decibelsToGain (-0.1f);
    float observedPeak = 0.0f;

    for (int block = 0; block < 32; ++block)
    {
        limiter.processBlock (input, output);
        observedPeak = std::max (observedPeak, peakMagnitude (output));
    }

    const auto& stats = limiter.getStatistics();
    const auto& table = limiter.getBusTable();

    check (observedPeak <= ceiling + 1.0e-5f, "all full-scale output never exceeds -0.1 dBFS ceiling");
    check (observedPeak > ceiling - 1.0e-5f, "limiter reaches configured ceiling after lookahead flush");
    check (stats.overloadBlocks == 32, "every full-scale block is counted as overload");
    check (stats.clippedSamples == 32U * 128U, "raw 64x full-scale samples are counted as clipped");
    check (nearlyEqual (stats.maximumInputPeak, 64.0f, 1.0e-4f), "pre-limit mix peak is 64");
    check (stats.peakHold > ceiling - 1.0e-4f, "master peak hold retains ceiling");
    check (stats.maximumGainReductionDb > 35.0f, "master gain reduction is about 36.1 dB");
    check (table.size() == 64, "64 bus table rows exist");

    bool allRowsUpdated = true;
    for (const auto& row : table)
    {
        allRowsUpdated = allRowsUpdated
                      && row.limiter.heldPeak > 0.01f
                      && row.limiter.heldPeak <= ceiling + 1.0e-5f
                      && row.limiter.gainReductionDb > 35.0f;
    }
    check (allRowsUpdated, "all 64 bus rows update peak hold and limiter reduction");
}

void checkSingleMute()
{
    std::cout << "\n[single muted bus]\n";

    BusPriorityMixLimiter limiter (optionsAt (48000.0, 0.0f, 0.0f));
    std::vector<int> ids;
    ids.reserve (64);

    for (int channel = 0; channel < 64; ++channel)
        ids.push_back (limiter.addBus (0, 0, 0.0f, { channel }));

    constexpr int mutedIndex = 42;
    check (limiter.setBusMuted (ids[static_cast<size_t> (mutedIndex)], true), "mute assignment succeeds");

    AudioBuffer<float> input (64, 128);
    AudioBuffer<float> output (2, 128);
    fillConstant (input, 1.0f);

    for (int block = 0; block < 4; ++block)
        limiter.processBlock (input, output);

    const auto& mutedRow = limiter.getBusTable()[static_cast<size_t> (mutedIndex)];
    check (mutedRow.muted, "muted row flag is present in table");
    check (mutedRow.limiter.totalGain == 0.0f, "muted row effective gain is zero");
    check (mutedRow.limiter.outputPeak == 0.0f, "muted row output peak is zero");
    check (mutedRow.limiter.heldPeak == 0.0f, "fresh muted row peak hold is zero");
    check (peakMagnitude (output) <= 1.0f + 1.0e-6f, "remaining 63 full-scale buses are limited");
    check (nearlyEqual (output.getReadPointer (0)[0], 1.0f, 1.0e-5f),
           "63 equal full-scale buses are limited to unity ceiling");
    check (limiter.getStatistics().overloadBlocks == 4, "63-bus overload is still counted");
    check (nearlyEqual (limiter.getStatistics().maximumInputPeak, 63.0f, 1.0e-5f),
           "muted channel is excluded from mix peak");

    BusPriorityMixLimiter solo (optionsAt (48000.0, 0.0f, 0.0f));
    const int soloId = solo.addBus (0, 0, 0.0f, { 0 });
    solo.setBusMuted (soloId, true);

    AudioBuffer<float> soloInput (1, 128);
    AudioBuffer<float> soloOutput (2, 128);
    fillConstant (soloInput, 1.0f);
    solo.processBlock (soloInput, soloOutput);

    check (peakMagnitude (soloOutput) == 0.0f, "only muted bus produces digital silence");
    check (solo.getStatistics().overloadBlocks == 0, "silent solo bus has no overload");
    check (solo.getBusTable()[0].limiter.heldPeak == 0.0f, "silent solo peak hold is zero");
}

void checkZeroLookahead()
{
    std::cout << "\n[lookahead zero]\n";

    BusPriorityMixLimiter limiter (optionsAt (48000.0, 0.0f, 0.0f));
    limiter.addBus (0, 0, 0.0f, { 0 });

    AudioBuffer<float> input (1, 128);
    AudioBuffer<float> output (1, 128);
    input.clear();
    input.getWritePointer (0)[0] = 2.0f;

    limiter.processBlock (input, output);

    check (limiter.getLookaheadSamples() == 0, "configured lookahead samples are zero");
    check (limiter.getLatencySamples() == 0, "reported latency is zero");
    check (nearlyEqual (output.getReadPointer (0)[0], 1.0f, 1.0e-6f), "current-block peak is limited immediately");
    check (output.getReadPointer (0)[1] == 0.0f, "non-peak samples remain zero");
    check (peakMagnitude (output) <= 1.0f + 1.0e-6f, "zero-lookahead output has no overload");

    limiter.setLookaheadMs (0.0f);
    check (limiter.getLookaheadSamples() == 0, "runtime zero lookahead update is accepted");
}

void checkSampleRateSwitch()
{
    std::cout << "\n[sample-rate switch]\n";

    auto options = optionsAt (44100.0, 10.0f, -0.1f);
    options.peakHoldMs = 100.0f;
    BusPriorityMixLimiter limiter (options);
    std::vector<int> ids;
    ids.reserve (64);

    for (int channel = 0; channel < 64; ++channel)
        ids.push_back (limiter.addBus (channel % 8, channel, 0.0f, { channel }));

    limiter.setBusPriority (ids[0], 9);
    limiter.setBusGainDb (ids[1], -3.0f);

    AudioBuffer<float> input (64, 128);
    AudioBuffer<float> output (2, 128);
    fillConstant (input, 1.0f);

    const float ceiling = Decibels::decibelsToGain (-0.1f);
    float observedPeak = 0.0f;

    for (int block = 0; block < 5; ++block)
    {
        limiter.processBlock (input, output);
        observedPeak = std::max (observedPeak, peakMagnitude (output));
    }

    limiter.prepare (48000.0, 128);
    check (limiter.getLookaheadSamples() == 480, "48 kHz converts 10 ms to 480 samples");
    check (limiter.getBusTable().size() == 64, "table survives sample-rate re-prepare");
    check (limiter.getBusTable()[0].priority == 9, "priority survives sample-rate switch");
    check (nearlyEqual (limiter.getBusTable()[1].gainDb, -3.0f, 1.0e-6f), "gain survives sample-rate switch");
    check (limiter.getStatistics().blocksProcessed == 0, "statistics reset on prepare");

    for (int block = 0; block < 10; ++block)
    {
        limiter.processBlock (input, output);
        observedPeak = std::max (observedPeak, peakMagnitude (output));
    }

    limiter.prepare (96000.0, 128);
    check (limiter.getLookaheadSamples() == 960, "96 kHz converts 10 ms to 960 samples");

    for (int block = 0; block < 20; ++block)
    {
        limiter.processBlock (input, output);
        observedPeak = std::max (observedPeak, peakMagnitude (output));
    }

    check (observedPeak <= ceiling + 1.0e-5f, "output remains limited across 44.1/48/96 kHz");
    check (limiter.getStatistics().blocksProcessed == 20, "block counting restarts after final prepare");
    check (limiter.getBusTable().size() == 64, "all rows remain after switching");
}

void checkPerformance64x128()
{
    std::cout << "\n[performance 64 channels x 128 samples]\n";

    BusPriorityLimiterOptions options;
    options.sampleRate = 48000.0;
    options.maxBlockSize = 128;
    options.ceilingDb = -0.1f;
    options.lookaheadMs = 5.0f;
    options.peakHoldMs = 1000.0f;

    BusPriorityMixLimiter limiter (options);
    for (int channel = 0; channel < 64; ++channel)
        limiter.addBus (channel % 8, channel, 0.0f, { channel });

    AudioBuffer<float> input (64, 128);
    AudioBuffer<float> output (2, 128);

    for (int channel = 0; channel < 64; ++channel)
    {
        float* pointer = input.getWritePointer (channel);
        for (int sample = 0; sample < 128; ++sample)
            pointer[sample] = 0.8f * std::sin (static_cast<float> (sample + channel));
    }

    constexpr int warmupBlocks = 256;
    for (int block = 0; block < warmupBlocks; ++block)
        limiter.processBlock (input, output);

    constexpr int measuredBlocks = 10000;
    std::vector<double> microseconds;
    microseconds.reserve (static_cast<size_t> (measuredBlocks));

    volatile float sink = 0.0f;

    for (int block = 0; block < measuredBlocks; ++block)
    {
        const auto start = std::chrono::steady_clock::now();
        limiter.processBlock (input, output);
        const auto end = std::chrono::steady_clock::now();

        microseconds.push_back (
            std::chrono::duration<double, std::micro> (end - start).count());
        sink += output.getReadPointer (0)[0];
    }

    std::sort (microseconds.begin(), microseconds.end());
    const double average = std::accumulate (microseconds.begin(), microseconds.end(), 0.0)
                         / static_cast<double> (microseconds.size());
    const double median = microseconds[static_cast<size_t> (measuredBlocks / 2)];
    const double p95 = microseconds[static_cast<size_t> (measuredBlocks * 95 / 100)];
    const double maximum = microseconds.back();

    std::cout << std::fixed << std::setprecision (3)
              << "average=" << average << " us, median=" << median << " us, "
              << "p95=" << p95 << " us, max=" << maximum << " us\n";
    std::cout << "checksum=" << sink << '\n';

    check (median <= 300.0, "median 64x128 block overhead is at most 0.3 ms");
    check (average <= 300.0, "average 64x128 block overhead is at most 0.3 ms");
    check (p95 <= 300.0, "p95 64x128 block overhead is at most 0.3 ms");
}

} // namespace

int main()
{
    std::cout << "BusPriorityMixLimiter boundary and performance check\n";
    checkAllFullScale();
    checkSingleMute();
    checkZeroLookahead();
    checkSampleRateSwitch();
    checkPerformance64x128();

    std::cout << "\n" << (failureCount == 0 ? "ALL CHECKS PASSED" : "CHECKS FAILED")
              << " (" << failureCount << " failures)\n";
    return failureCount == 0 ? 0 : 1;
}
