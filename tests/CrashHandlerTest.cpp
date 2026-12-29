// Unit tests for octarine::CrashHandler:
//   1. Sanitizer builds cleanly report Install() == false and IsInstalled() == false.
//   2. Non-sanitizer builds reject empty saveDataPath and support Install/IsInstalled/CrashDirectory/Uninstall.
//   3. POSIX child subprocess installs CrashHandler, raises SIGSEGV, terminates via signal, and emits
//      a non-empty crashes/crash_*.txt containing buildVersion, signal name, and hex frame PCs.

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "General/CrashHandler.h"
#include "TestHarness.h"

#if !defined(_WIN32) && !defined(__ANDROID__)
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OCTARINE_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define OCTARINE_TEST_UNDER_SANITIZER 1
#endif
#endif

using octarine::CrashHandler;
using octarine::test::Check;
namespace fs = std::filesystem;

namespace {

#if !defined(OCTARINE_TEST_UNDER_SANITIZER) && !defined(_WIN32) && !defined(__ANDROID__)
std::string ReadWholeFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void VerifyPosixSubprocessCrashDump(const fs::path& childSaveDir) {
  std::cout.flush();
  std::cerr.flush();

  const pid_t pid = ::fork();
  Check(pid >= 0, "fork() succeeds for crash-handler child test");
  if (pid < 0) {
    return;
  }

  if (pid == 0) {
    if (!CrashHandler::Install(childSaveDir.string(), "test-0.4.2")) {
      ::_exit(99);
    }
    static_cast<void>(::raise(SIGSEGV));
    ::_exit(98);
  }

  int status = 0;
  pid_t waited = ::waitpid(pid, &status, 0);
  while (waited < 0 && errno == EINTR) {
    waited = ::waitpid(pid, &status, 0);
  }

  Check(waited == pid, "waitpid() reaps crash-handler child");
  Check(WIFSIGNALED(status), "child process terminated by signal (SIG_DFL re-raise worked)");
  if (WIFSIGNALED(status)) {
    Check(WTERMSIG(status) == SIGSEGV, "child process died specifically from SIGSEGV");
  }

  const fs::path crashesDir = childSaveDir / "crashes";
  Check(fs::exists(crashesDir) && fs::is_directory(crashesDir), "child created crashes/ directory");

  fs::path foundDump{};
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(crashesDir, ec)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const std::string name = entry.path().filename().string();
    if (name.starts_with("crash_") && name.ends_with(".txt")) {
      foundDump = entry.path();
      break;
    }
  }

  Check(!foundDump.empty(), "found crash_*.txt dump file in child crashes/ directory");
  if (!foundDump.empty()) {
    const std::string contents = ReadWholeFile(foundDump);
    Check(!contents.empty(), "crash dump file is non-empty");
    Check(contents.find("test-0.4.2") != std::string::npos, "crash dump contains buildVersion");
    Check(contents.find("SIGSEGV") != std::string::npos, "crash dump contains signal name");
    Check(contents.find("0x") != std::string::npos, "crash dump contains hex frame PCs");
  }
}
#endif

}  // namespace

OCTARINE_TEST_SUITE(CrashHandlerTest) {
  const fs::path rootDir = fs::temp_directory_path() / "octarine-crash-handler-test";
  std::error_code ec;
  fs::remove_all(rootDir, ec);

#if defined(OCTARINE_TEST_UNDER_SANITIZER)
  Check(!CrashHandler::Install(rootDir.string(), "test-0.4.2"),
        "CrashHandler::Install is a clean no-op returning false under sanitizers");
  Check(!CrashHandler::IsInstalled(), "CrashHandler::IsInstalled remains false under sanitizers");
  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
#else
  Check(!CrashHandler::Install("", "test-0.4.2"), "CrashHandler::Install rejects empty saveDataPath");
  Check(!CrashHandler::IsInstalled(), "CrashHandler::IsInstalled is false after rejected install");

  const fs::path lifecycleDir = rootDir / "lifecycle";
  Check(CrashHandler::Install(lifecycleDir.string(), "test-0.4.2"), "CrashHandler::Install succeeds");
  Check(CrashHandler::IsInstalled(), "CrashHandler::IsInstalled is true after install");
  Check(!CrashHandler::CrashDirectory().empty(), "CrashHandler::CrashDirectory is non-empty when installed");
  Check(fs::exists(lifecycleDir / "crashes"), "CrashHandler::Install creates crashes/ directory");

  // Re-installing while already installed cleanly swaps directories.
  const fs::path reinstallDir = rootDir / "reinstall";
  Check(CrashHandler::Install(reinstallDir.string(), "test-0.4.3"), "CrashHandler::Install re-install succeeds");
  Check(CrashHandler::CrashDirectory().find("reinstall") != std::string::npos,
        "CrashHandler::CrashDirectory reflects re-installed directory");

#if !defined(_WIN32) && !defined(__ANDROID__)
  // Exercise the async-signal-safe report formatter in-process across all signal names.
  Check(CrashHandler::WriteDiagnosticReport("", SIGSEGV, reinterpret_cast<const void*>(0x1234)),
        "WriteDiagnosticReport writes default crash file in installed directory");
  const fs::path diagFile = reinstallDir / "diag_report.txt";
  const int testSignals[] = {SIGABRT, SIGBUS, SIGFPE, SIGILL, 999};
  const char* expectedNames[] = {"SIGABRT", "SIGBUS", "SIGFPE", "SIGILL", "UNKNOWN"};
  for (size_t i = 0; i < 5; ++i) {
    Check(CrashHandler::WriteDiagnosticReport(diagFile.string(), testSignals[i], nullptr),
          "WriteDiagnosticReport succeeds for explicit path");
    const std::string report = ReadWholeFile(diagFile);
    Check(report.find("test-0.4.3") != std::string::npos, "diagnostic report contains build version");
    Check(report.find(expectedNames[i]) != std::string::npos, "diagnostic report contains signal name");
    Check(report.find("frames:") != std::string::npos, "diagnostic report contains frame count");
  }
  Check(!CrashHandler::WriteDiagnosticReport(std::string(1200, 'x'), SIGSEGV, nullptr),
        "WriteDiagnosticReport rejects path exceeding buffer limit");
#endif

  CrashHandler::Uninstall();
  Check(!CrashHandler::IsInstalled(), "CrashHandler::IsInstalled is false after Uninstall");
  Check(CrashHandler::CrashDirectory().empty(), "CrashHandler::CrashDirectory is empty after Uninstall");
  Check(!CrashHandler::WriteDiagnosticReport("", SIGSEGV, nullptr),
        "WriteDiagnosticReport with empty path returns false when uninstalled");

  // Oversized save path is rejected cleanly.
  const std::string oversizedPath = (rootDir / std::string(1100, 'a')).string();
  Check(!CrashHandler::Install(oversizedPath, "test-0.4.3"), "CrashHandler::Install rejects oversized path");

#if !defined(_WIN32) && !defined(__ANDROID__)
  VerifyPosixSubprocessCrashDump(rootDir / "subprocess");
#endif

  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
#endif
}
