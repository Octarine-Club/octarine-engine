#include <iostream>
#include <string_view>

#include "TestHarness.h"

int main(int argc, char** argv) {
  const auto& suites = octarine::test::GetSuites();

  if (argc >= 2 && std::string_view(argv[1]) == "--list") {
    for (const auto& suite : suites) {
      std::cout << suite.name << "\n";
    }
    return 0;
  }

  if (argc >= 2) {
    const std::string_view target(argv[1]);
    for (const auto& suite : suites) {
      if (target == suite.name) {
        octarine::test::ResetFailures();
        return suite.fn();
      }
    }
    std::cerr << "Unknown test suite: " << target << "\n";
    return 2;
  }

  int failedSuites = 0;
  for (const auto& suite : suites) {
    octarine::test::ResetFailures();
    const int rc = suite.fn();
    if (rc != 0) {
      std::cerr << "[SUITE FAILED] " << suite.name << " (exit=" << rc << ")\n";
      ++failedSuites;
    }
  }
  return failedSuites == 0 ? 0 : 1;
}
