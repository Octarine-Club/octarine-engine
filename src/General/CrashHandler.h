#pragma once

#include <string>

namespace octarine {

// Minimal, zero-heap-allocation-in-handler OS crash handler.
// - Windows: SetUnhandledExceptionFilter + dbghelp.dll MiniDumpWriteDump -> <saveDataPath>/crashes/crash_<ts>.dmp
// - macOS / Linux: sigaltstack + sigaction (SIGSEGV/SIGABRT/SIGBUS/SIGFPE/SIGILL) ->
//   <saveDataPath>/crashes/crash_<ts>_<pid>.txt, then restores SIG_DFL and re-raises so native OS
//   crash reporters (macOS .ips / core dumps) still fire.
// Automatically disabled (Install returns false) under ASan / TSan.
class CrashHandler {
 public:
  CrashHandler() = delete;

  // Installs the OS crash handler, creating <saveDataPath>/crashes/ and pre-populating static
  // buffers for async-signal-safe use. Returns false if disabled (sanitizers/unsupported platform),
  // if saveDataPath is empty/too long, or if OS registration fails.
  static bool Install(const std::string& saveDataPath, const std::string& buildVersion);

  // Restores previously registered OS handlers and clears installed state. Safe no-op if not installed.
  static void Uninstall();

  [[nodiscard]] static bool IsInstalled();
  [[nodiscard]] static std::string CrashDirectory();

  // Writes a crash/diagnostic report using the async-signal-safe POSIX formatter without raising
  // a fatal signal. If outPath is empty, writes into the installed crash directory using the
  // standard crash_<ts>_<pid>.txt naming. Returns false if not supported or if file open fails.
  static bool WriteDiagnosticReport(const std::string& outPath, int signalNumber, const void* faultAddress = nullptr);
};

}  // namespace octarine
