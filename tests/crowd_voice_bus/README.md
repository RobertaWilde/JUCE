# CrowdVoiceBus checks

This standalone CMake project builds two Linux verification targets against the
JUCE sources in this repository:

- `crowd_voice_bus_check`: a 200-source loudness/peak check, an exact two-hour
  sample-clock check, and a 200-source x 128-sample CPU comparison against a
  raw floating-point sum baseline.
- `crowd_voice_juce_unit_runner`: runs the registered `CrowdVoiceBus` JUCE
  `UnitTest` class through `UnitTestRunner`.

Build and run:

```sh
cmake -S tests/crowd_voice_bus -B /tmp/crowd-voice-check
cmake --build /tmp/crowd-voice-check --parallel
/tmp/crowd-voice-check/crowd_voice_bus_check
/tmp/crowd-voice-check/crowd_voice_juce_unit_runner
```

The acceptance gates exercised here are:

- 200 simultaneous sources remain at or below the configured RMS budget.
- Every finite input sample is delivered below full scale, with zero clipped
  samples reported.
- Voice-role sources receive priority while ambience is ducked.
- CPU cost stays at or below `1.2x` a raw 200-source sum in the same process.
- Source add/remove/gain/role updates are atomic and safe during rendering.
- Two render callbacks cannot mutate DSP state concurrently.
- 48 kHz playback for two hours produces exactly `345600000` samples and
  `7200.0` seconds.

`crowd_voice_bus_check` prints the measured per-block timings and CPU ratio. The
Release configuration is the reference configuration for the CPU gate.

Minimal integration:

```cpp
juce::CrowdVoiceBusOptions options;
options.sampleRate = 48000.0;
options.maxBlockSize = 128;
options.loudnessBudgetDb = -18.0f;

juce::CrowdVoiceBus bus (options);
const auto voiceId = bus.addSource (juce::CrowdSourceRole::voice);

std::array<const float*, juce::CrowdVoiceBus::maxSources> sources {};
sources[static_cast<std::size_t> (voiceId)] = voiceBlock;

float* outputs[] = { left, right };
bus.tryProcessBlock (sources.data(), juce::CrowdVoiceBus::maxSources,
                     outputs, 2, numSamples);
```
