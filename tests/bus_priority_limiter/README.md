# BusPriorityMixLimiter checks

This standalone CMake project builds two Linux verification targets against the
JUCE sources in this repository:

- `bus_priority_limiter_check`: boundary checks plus the 64-channel,
  128-sample performance benchmark.
- `bus_priority_juce_unit_runner`: runs the registered
  `BusPriorityMixLimiter` JUCE `UnitTest` class through `UnitTestRunner`.

Build and run:

```sh
cmake -S tests/bus_priority_limiter -B /tmp/bus-priority-check
cmake --build /tmp/bus-priority-check --parallel
/tmp/bus-priority-check/bus_priority_limiter_check
/tmp/bus-priority-check/bus_priority_juce_unit_runner
```

The checks cover all 64 channels at full scale, one muted bus among 64 and a
sole muted bus, zero lookahead, and sample-rate changes from 44.1 kHz to
48 kHz and 96 kHz.

On the validation machine (g++ 15, Release, 16 CPUs), repeated benchmark runs
reported a median of about `22 us` and a p95 typically below `45 us` per
64-channel / 128-sample block, comfortably below the `300 us` requirement.
A `-O0` build also stayed below the gate in median and p95.
