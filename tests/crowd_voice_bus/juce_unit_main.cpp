#include <juce_core/juce_core.h>

#include <iostream>

int main()
{
    juce::UnitTestRunner runner;
    runner.setAssertOnFailure (false);
    runner.runTestsWithName ("CrowdVoiceBus", 82166);

    if (runner.getNumResults() == 0)
    {
        std::cerr << "No CrowdVoiceBus tests were registered\n";
        return 2;
    }

    int totalPasses = 0;
    int totalFailures = 0;

    for (int index = 0; index < runner.getNumResults(); ++index)
    {
        const auto* result = runner.getResult (index);
        totalPasses += result->passes;
        totalFailures += result->failures;

        std::cout << result->unitTestName.toStdString()
                  << " / " << result->subcategoryName.toStdString()
                  << " passes=" << result->passes
                  << " failures=" << result->failures << '\n';

        for (const auto& message : result->messages)
            std::cout << "  " << message.toStdString() << '\n';
    }

    std::cout << (totalFailures == 0 ? "JUCE CROWD VOICE UNIT TESTS PASSED"
                                     : "JUCE CROWD VOICE UNIT TESTS FAILED")
              << " passes=" << totalPasses << " failures=" << totalFailures << '\n';

    return totalFailures == 0 ? 0 : 1;
}
