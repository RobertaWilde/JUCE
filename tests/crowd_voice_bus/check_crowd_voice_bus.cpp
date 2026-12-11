#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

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

double secondsFor (const std::chrono::steady_clock::duration& duration)
{
    return std::chrono::duration<double> (duration).count();
}

void fillSource (std::vector<float>& source, int sourceIndex)
{
    for (std::size_t sample = 0; sample < source.size(); ++sample)
    {
        const auto phase = 0.0173f * static_cast<float> (sample)
                         + 0.041f * static_cast<float> (sourceIndex);
        source[sample] = 0.5f * std::sin (phase);
    }
}

void baselineMix (const float* const* sources,
                  int numSources,
                  float* output,
                  int numSamples)
{
    std::fill (output, output + numSamples, 0.0f);

    for (int sourceIndex = 0; sourceIndex < numSources; ++sourceIndex)
    {
        const auto* input = sources[sourceIndex];
        for (int sample = 0; sample < numSamples; ++sample)
            output[sample] += input[sample];
    }
}

void checkTwoHundredSourceMix()
{
    std::cout << "\n[200 sources: loudness, peak and clipping]\n";

    constexpr int numSources = 200;
    constexpr int blockSize = 128;

    juce::CrowdVoiceBusOptions options;
    options.sampleRate = 48000.0;
    options.maxBlockSize = blockSize;
    options.loudnessBudgetDb = -18.0f;
    options.peakCeilingDb = -0.1f;

    juce::CrowdVoiceBus bus (options);
    std::array<std::vector<float>, numSources> sourceStorage;
    std::array<const float*, juce::CrowdVoiceBus::maxSources> sourceChannels {};
    bool sourceIdsAreStable = true;

    for (int sourceIndex = 0; sourceIndex < numSources; ++sourceIndex)
    {
        auto& source = sourceStorage[static_cast<std::size_t> (sourceIndex)];
        source.resize (blockSize);
        fillSource (source, sourceIndex);
        const auto sourceId = bus.addSource();
        sourceIdsAreStable = sourceIdsAreStable && sourceId == sourceIndex;

        if (sourceId >= 0)
            sourceChannels[static_cast<std::size_t> (sourceId)] = source.data();
    }

    check (sourceIdsAreStable, "source IDs are stable and sequential");

    std::vector<float> output (blockSize);
    float* outputChannels[] = { output.data() };
    double energy = 0.0;
    std::uint64_t sampleCount = 0;
    float peak = 0.0f;
    bool allRendered = true;

    for (int block = 0; block < 1000; ++block)
    {
        allRendered = allRendered
                   && bus.tryProcessBlock (sourceChannels.data(),
                                           numSources,
                                           outputChannels,
                                           1,
                                           blockSize);

        for (const auto sample : output)
        {
            energy += static_cast<double> (sample) * static_cast<double> (sample);
            peak = std::max (peak, std::abs (sample));
            ++sampleCount;
        }
    }

    const auto statistics = bus.getStatistics();
    const auto integratedDb = 10.0 * std::log10 (energy / static_cast<double> (sampleCount));
    const auto ceiling = juce::Decibels::decibelsToGain (options.peakCeilingDb);

    check (allRendered, "all blocks are accepted");
    check (integratedDb <= options.loudnessBudgetDb + 0.01,
           "integrated output RMS stays inside the -18 dBFS budget");
    check (peak <= ceiling + 1.0e-6f,
           "output peak stays below the configured ceiling");
    check (statistics.clippedSamples == 0, "the bus reports zero clipped samples");
    check (statistics.maximumOutputPeak <= 1.0f, "no output sample reaches full scale");
    check (statistics.budgetEngagedBlocks == 1000,
           "the loudness budget engages on every crowded block");
}

void checkSampleClock()
{
    std::cout << "\n[two-hour sample clock]\n";

    constexpr double sampleRate = 48000.0;
    constexpr int blockSize = 48000;
    constexpr std::uint64_t expectedSamples = 345600000;

    juce::CrowdVoiceBusOptions options;
    options.sampleRate = sampleRate;
    options.maxBlockSize = blockSize;

    juce::CrowdVoiceBus bus (options);
    std::vector<float> output (blockSize);
    float* outputChannels[] = { output.data() };
    const auto numBlocks = expectedSamples / static_cast<std::uint64_t> (blockSize);
    bool allRendered = true;

    for (std::uint64_t block = 0; block < numBlocks; ++block)
        allRendered = allRendered
                   && bus.tryProcessBlock (nullptr, 0, outputChannels, 1, blockSize);

    check (allRendered, "every two-hour block is accepted");
    check (bus.getRenderedSampleCount() == expectedSamples,
           "the sample count is exactly 345,600,000 after two hours");
    check (std::abs (bus.getRenderedTimeSeconds() - 7200.0) <= 1.0e-9,
           "the derived time is exactly 7200 seconds");
    check (bus.getBlockCount() == numBlocks, "the block count has no accumulated slip");
}

double measureBaseline (const float* const* sources,
                        int numSources,
                        float* output,
                        int blockSize,
                        int iterations,
                        float& sink)
{
    const auto start = std::chrono::steady_clock::now();

    for (int iteration = 0; iteration < iterations; ++iteration)
    {
        baselineMix (sources, numSources, output, blockSize);
        sink += output[static_cast<std::size_t> (iteration % blockSize)];
    }

    return secondsFor (std::chrono::steady_clock::now() - start);
}

double measureBus (juce::CrowdVoiceBus& bus,
                   const float* const* sources,
                   int numSources,
                   float* const* output,
                   int blockSize,
                   int iterations,
                   float& sink)
{
    const auto start = std::chrono::steady_clock::now();

    for (int iteration = 0; iteration < iterations; ++iteration)
    {
        if (! bus.tryProcessBlock (sources, numSources, output, 1, blockSize))
            return -1.0;

        sink += output[0][static_cast<std::size_t> (iteration % blockSize)];
    }

    return secondsFor (std::chrono::steady_clock::now() - start);
}

void checkCpuAgainstBaseline()
{
    std::cout << "\n[CPU: 200 sources x 128 samples]\n";

    constexpr int numSources = 200;
    constexpr int blockSize = 128;
    constexpr int iterations = 1000;
    constexpr int rounds = 9;

    std::array<std::vector<float>, numSources> sourceStorage;
    std::array<const float*, juce::CrowdVoiceBus::maxSources> sourceChannels {};

    for (int sourceIndex = 0; sourceIndex < numSources; ++sourceIndex)
    {
        auto& source = sourceStorage[static_cast<std::size_t> (sourceIndex)];
        source.resize (blockSize);
        fillSource (source, sourceIndex);
        sourceChannels[static_cast<std::size_t> (sourceIndex)] = source.data();
    }

    juce::CrowdVoiceBusOptions options;
    options.sampleRate = 48000.0;
    options.maxBlockSize = blockSize;
    options.loudnessBudgetDb = -18.0f;
    options.peakCeilingDb = -0.1f;

    juce::CrowdVoiceBus bus (options);
    for (int sourceIndex = 0; sourceIndex < numSources; ++sourceIndex)
        bus.addSource();

    std::vector<float> baselineOutput (blockSize);
    std::vector<float> busOutput (blockSize);
    float* busOutputChannels[] = { busOutput.data() };
    float sink = 0.0f;

    (void) measureBaseline (sourceChannels.data(), numSources, baselineOutput.data(),
                            blockSize, 100, sink);
    (void) measureBus (bus, sourceChannels.data(), numSources, busOutputChannels,
                       blockSize, 100, sink);

    std::vector<double> baselineTimes;
    std::vector<double> busTimes;
    baselineTimes.reserve (rounds);
    busTimes.reserve (rounds);

    for (int round = 0; round < rounds; ++round)
    {
        baselineTimes.push_back (
            measureBaseline (sourceChannels.data(), numSources, baselineOutput.data(),
                             blockSize, iterations, sink));
        busTimes.push_back (
            measureBus (bus, sourceChannels.data(), numSources, busOutputChannels,
                        blockSize, iterations, sink));
    }

    const auto median = [] (std::vector<double> values)
    {
        std::sort (values.begin(), values.end());
        return values[values.size() / 2];
    };

    const auto baselinePerBlock = median (baselineTimes) / iterations;
    const auto busPerBlock = median (busTimes) / iterations;
    const auto ratio = busPerBlock / baselinePerBlock;

    std::cout << std::fixed << std::setprecision (6)
              << "baseline_per_block_us=" << baselinePerBlock * 1.0e6 << '\n'
              << "bus_per_block_us=" << busPerBlock * 1.0e6 << '\n'
              << "cpu_ratio=" << ratio << " (limit 1.2)\n"
              << "sink=" << sink << '\n';

#if defined (NDEBUG)
    check (ratio <= 1.2, "200-source bus CPU cost is no more than 1.2x the raw sum baseline");
#else
    std::cout << "SKIP: the CPU ratio gate is enforced for optimised builds\n";
#endif
    check (bus.getStatistics().clippedSamples == 0, "benchmark output has zero clipping");
}

} // namespace

int main()
{
    checkTwoHundredSourceMix();
    checkSampleClock();
    checkCpuAgainstBaseline();

    std::cout << (failureCount == 0 ? "\nALL CROWD VOICE BUS CHECKS PASSED\n"
                                   : "\nCROWD VOICE BUS CHECKS FAILED\n");
    return failureCount == 0 ? 0 : 1;
}
