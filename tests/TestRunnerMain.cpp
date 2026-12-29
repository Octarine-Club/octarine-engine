#include <cstdio>
#include <exception>
#include <iostream>
#include <string_view>

#ifdef _WIN32
#include <crtdbg.h>

#include <cstdlib>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "TestHarness.h"

namespace {

void ConfigureHeadlessErrorReporting() {
#ifdef _WIN32
  // Route MSVC CRT debug assertions and abort() to stderr instead of blocking headless CI runners on modal dialogs.
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  _set_abort_behavior(0U, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#ifdef _DEBUG
  _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
  _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
  _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
  _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
#endif
}

int RunTestRunner(int argc, char** argv) {
  ConfigureHeadlessErrorReporting();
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

}  // namespace

int main(int argc, char** argv) {
  try {
    return RunTestRunner(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[TEST RUNNER EXCEPTION] %s\n", e.what());
    return 1;
  } catch (...) {
    std::fprintf(stderr, "[TEST RUNNER EXCEPTION] unknown exception\n");
    return 1;
  }
}
