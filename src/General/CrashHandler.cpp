#include "General/CrashHandler.h"

#include <string>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER 1
#endif
#endif

#if !defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) && !defined(__ANDROID__)
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>

#include "General/Logger.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <dbghelp.h>
// clang-format on
#else
#include <execinfo.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <ctime>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <link.h>
#endif
#endif
#endif

namespace octarine {

#if !defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) && !defined(__ANDROID__)
namespace {

constexpr std::size_t kCrashDirBufferSize = 1024;
constexpr std::size_t kBuildVersionBufferSize = 128;
constexpr std::size_t kFilenameReserveBytes = 64;

char g_crash_dir[kCrashDirBufferSize]{};
std::size_t g_crash_dir_len = 0;
char g_build_version[kBuildVersionBufferSize]{};
std::size_t g_build_version_len = 0;
bool g_installed = false;
std::atomic_flag g_in_handler{};

void ClearStaticBuffers() {
  g_crash_dir[0] = '\0';
  g_crash_dir_len = 0;
  g_build_version[0] = '\0';
  g_build_version_len = 0;
}

bool PopulateStaticBuffers(const std::filesystem::path& crashDirPath, const std::string& buildVersion) {
  std::string dirStr = crashDirPath.string();
  if (dirStr.empty()) {
    return false;
  }
#if defined(_WIN32)
  constexpr char kSep = '\\';
  if (dirStr.back() != '\\' && dirStr.back() != '/') {
    dirStr.push_back(kSep);
  }
#else
  constexpr char kSep = '/';
  if (dirStr.back() != '/') {
    dirStr.push_back(kSep);
  }
#endif

  if (dirStr.size() + kFilenameReserveBytes >= kCrashDirBufferSize) {
    Logger::Warn("CrashHandler: crash directory path exceeds static buffer limit: " + dirStr);
    return false;
  }

  std::memcpy(g_crash_dir, dirStr.data(), dirStr.size());
  g_crash_dir[dirStr.size()] = '\0';
  g_crash_dir_len = dirStr.size();

  const std::string effectiveVersion = buildVersion.empty() ? std::string("unknown") : buildVersion;
  const std::size_t copyLen =
      effectiveVersion.size() < (kBuildVersionBufferSize - 1) ? effectiveVersion.size() : (kBuildVersionBufferSize - 1);
  std::memcpy(g_build_version, effectiveVersion.data(), copyLen);
  g_build_version[copyLen] = '\0';
  g_build_version_len = copyLen;
  return true;
}

bool EnsureCrashDirectory(const std::filesystem::path& crashDirPath) {
  std::error_code ec;
  std::filesystem::create_directories(crashDirPath, ec);
  if (ec) {
    Logger::Warn("CrashHandler: failed to create directory '" + crashDirPath.string() + "': " + ec.message());
    return false;
  }
  return true;
}

#if defined(_WIN32)

wchar_t g_crash_dir_wide[kCrashDirBufferSize]{};
std::size_t g_crash_dir_wide_len = 0;
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
HMODULE g_dbghelp_module = nullptr;
MiniDumpWriteDumpFn g_minidump_write_dump = nullptr;

bool PopulateWideCrashDir(const std::filesystem::path& crashDirPath) {
  std::wstring wideDir = crashDirPath.native();
  if (wideDir.empty()) {
    return false;
  }
  if (wideDir.back() != L'\\' && wideDir.back() != L'/') {
    wideDir.push_back(L'\\');
  }
  if (wideDir.size() + kFilenameReserveBytes >= kCrashDirBufferSize) {
    return false;
  }
  std::memcpy(g_crash_dir_wide, wideDir.data(), wideDir.size() * sizeof(wchar_t));
  g_crash_dir_wide[wideDir.size()] = L'\0';
  g_crash_dir_wide_len = wideDir.size();
  return true;
}

std::size_t AppendWideAscii(wchar_t* dst, std::size_t offset, std::size_t capacity, const wchar_t* src) {
  while (*src != L'\0' && offset + 1 < capacity) {
    dst[offset++] = *src++;
  }
  dst[offset] = L'\0';
  return offset;
}

std::size_t AppendWideUint(wchar_t* dst, std::size_t offset, std::size_t capacity, std::uint64_t value) {
  wchar_t digits[32]{};
  std::size_t count = 0;
  do {
    digits[count++] = static_cast<wchar_t>(L'0' + (value % 10));
    value /= 10;
  } while (value != 0 && count < sizeof(digits) / sizeof(digits[0]));
  while (count > 0 && offset + 1 < capacity) {
    dst[offset++] = digits[--count];
  }
  dst[offset] = L'\0';
  return offset;
}

LONG WINAPI UnhandledExceptionHandler(EXCEPTION_POINTERS* exceptionPointers) {
  if (g_in_handler.test_and_set(std::memory_order_acq_rel)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  const std::uint64_t fileTime = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  const std::uint64_t unixSeconds =
      fileTime > 116444736000000000ULL ? (fileTime - 116444736000000000ULL) / 10000000ULL : 0;

  wchar_t dumpPath[kCrashDirBufferSize]{};
  std::size_t pos = 0;
  if (g_crash_dir_wide_len + kFilenameReserveBytes < kCrashDirBufferSize) {
    std::memcpy(dumpPath, g_crash_dir_wide, g_crash_dir_wide_len * sizeof(wchar_t));
    pos = g_crash_dir_wide_len;
    dumpPath[pos] = L'\0';
  }
  pos = AppendWideAscii(dumpPath, pos, kCrashDirBufferSize, L"crash_");
  pos = AppendWideUint(dumpPath, pos, kCrashDirBufferSize, unixSeconds);
  pos = AppendWideAscii(dumpPath, pos, kCrashDirBufferSize, L".dmp");

  HANDLE dumpFile =
      CreateFileW(dumpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (dumpFile != INVALID_HANDLE_VALUE) {
    if (g_minidump_write_dump != nullptr) {
      MINIDUMP_EXCEPTION_INFORMATION mei{};
      mei.ThreadId = GetCurrentThreadId();
      mei.ExceptionPointers = exceptionPointers;
      mei.ClientPointers = FALSE;
      const auto dumpType =
          static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
      g_minidump_write_dump(GetCurrentProcess(), GetCurrentProcessId(), dumpFile, dumpType, &mei, nullptr, nullptr);
    }
    CloseHandle(dumpFile);
  }

  return EXCEPTION_CONTINUE_SEARCH;
}

#else

constexpr std::size_t kAltStackSize = 65536;
constexpr int kMaxBacktraceFrames = 64;
constexpr std::array<int, 5> kCrashSignals = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};

alignas(16) unsigned char g_alt_stack[kAltStackSize]{};
stack_t g_prev_alt_stack{};
bool g_alt_stack_installed = false;
struct sigaction g_prev_actions[kCrashSignals.size()]{};
std::uintptr_t g_image_slide = 0;

#if defined(__linux__)
int CaptureMainImageBase(struct dl_phdr_info* info, std::size_t /*size*/, void* data) {
  if (info != nullptr && info->dlpi_name != nullptr && info->dlpi_name[0] == '\0') {
    *static_cast<std::uintptr_t*>(data) = static_cast<std::uintptr_t>(info->dlpi_addr);
    return 1;
  }
  return 0;
}
#endif

std::uintptr_t QueryImageSlide() {
#if defined(__APPLE__)
  return static_cast<std::uintptr_t>(_dyld_get_image_vmaddr_slide(0));
#elif defined(__linux__)
  std::uintptr_t base = 0;
  dl_iterate_phdr(&CaptureMainImageBase, &base);
  return base;
#else
  return 0;
#endif
}

void WriteAll(const int fd, const char* data, const std::size_t len) {
  std::size_t written = 0;
  while (written < len) {
    const ssize_t rc = ::write(fd, data + written, len - written);
    if (rc > 0) {
      written += static_cast<std::size_t>(rc);
    } else if (rc < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
}

void WriteCStr(const int fd, const char* str) {
  std::size_t len = 0;
  while (str[len] != '\0') {
    ++len;
  }
  WriteAll(fd, str, len);
}

std::size_t AppendCStr(char* dst, std::size_t offset, std::size_t capacity, const char* src) {
  while (*src != '\0' && offset + 1 < capacity) {
    dst[offset++] = *src++;
  }
  dst[offset] = '\0';
  return offset;
}

std::size_t AppendUintDec(char* dst, std::size_t offset, std::size_t capacity, std::uint64_t value) {
  char digits[32]{};
  std::size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0 && count < sizeof(digits));
  while (count > 0 && offset + 1 < capacity) {
    dst[offset++] = digits[--count];
  }
  dst[offset] = '\0';
  return offset;
}

std::size_t AppendUintHex(char* dst, std::size_t offset, std::size_t capacity, std::uintptr_t value) {
  constexpr char kHexDigits[] = "0123456789abcdef";
  offset = AppendCStr(dst, offset, capacity, "0x");
  char digits[24]{};
  std::size_t count = 0;
  do {
    digits[count++] = kHexDigits[value & 0xFU];
    value >>= 4U;
  } while (value != 0 && count < sizeof(digits));
  while (count > 0 && offset + 1 < capacity) {
    dst[offset++] = digits[--count];
  }
  dst[offset] = '\0';
  return offset;
}

const char* SignalName(const int sig) {
  switch (sig) {
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGFPE:
      return "SIGFPE";
    case SIGILL:
      return "SIGILL";
    default:
      return "UNKNOWN";
  }
}

void BuildCrashFilePath(char* outPath, const std::size_t capacity) {
  std::size_t pos = 0;
  if (g_crash_dir_len + kFilenameReserveBytes < capacity) {
    std::memcpy(outPath, g_crash_dir, g_crash_dir_len);
    pos = g_crash_dir_len;
    outPath[pos] = '\0';
  }
  const std::time_t now = ::time(nullptr);
  const std::uint64_t ts = now > 0 ? static_cast<std::uint64_t>(now) : 0;
  const pid_t pid = ::getpid();
  const std::uint64_t pidNum = pid > 0 ? static_cast<std::uint64_t>(pid) : 0;

  pos = AppendCStr(outPath, pos, capacity, "crash_");
  pos = AppendUintDec(outPath, pos, capacity, ts);
  pos = AppendCStr(outPath, pos, capacity, "_");
  pos = AppendUintDec(outPath, pos, capacity, pidNum);
  static_cast<void>(AppendCStr(outPath, pos, capacity, ".txt"));
}

void WriteCrashHeader(const int fd, const int sig, const siginfo_t* info) {
  char buf[512]{};
  std::size_t pos = 0;
  pos = AppendCStr(buf, pos, sizeof(buf), "build_version: ");
  if (g_build_version_len > 0) {
    pos = AppendCStr(buf, pos, sizeof(buf), g_build_version);
  }
  pos = AppendCStr(buf, pos, sizeof(buf), "\nsignal: ");
  pos = AppendCStr(buf, pos, sizeof(buf), SignalName(sig));
  pos = AppendCStr(buf, pos, sizeof(buf), " (");
  pos = AppendUintDec(buf, pos, sizeof(buf), sig > 0 ? static_cast<std::uint64_t>(sig) : 0);
  pos = AppendCStr(buf, pos, sizeof(buf), ")\nsi_addr: ");
  const std::uintptr_t faultAddr = info != nullptr ? reinterpret_cast<std::uintptr_t>(info->si_addr) : 0;
  pos = AppendUintHex(buf, pos, sizeof(buf), faultAddr);
  pos = AppendCStr(buf, pos, sizeof(buf), "\nimage_slide: ");
  pos = AppendUintHex(buf, pos, sizeof(buf), g_image_slide);
  pos = AppendCStr(buf, pos, sizeof(buf), "\n");
  WriteAll(fd, buf, pos);
}

void WriteCrashBacktrace(const int fd) {
  void* frames[kMaxBacktraceFrames]{};
  const int count = ::backtrace(frames, kMaxBacktraceFrames);
  if (count <= 0) {
    WriteCStr(fd, "frames: 0\n");
    return;
  }

  char line[96]{};
  std::size_t pos = AppendCStr(line, 0, sizeof(line), "frames: ");
  pos = AppendUintDec(line, pos, sizeof(line), static_cast<std::uint64_t>(count));
  pos = AppendCStr(line, pos, sizeof(line), "\n");
  WriteAll(fd, line, pos);

  for (int i = 0; i < count; ++i) {
    pos = AppendCStr(line, 0, sizeof(line), "  [");
    pos = AppendUintDec(line, pos, sizeof(line), static_cast<std::uint64_t>(i));
    pos = AppendCStr(line, pos, sizeof(line), "] ");
    pos = AppendUintHex(line, pos, sizeof(line), reinterpret_cast<std::uintptr_t>(frames[i]));
    pos = AppendCStr(line, pos, sizeof(line), "\n");
    WriteAll(fd, line, pos);
  }

  WriteCStr(fd, "symbols:\n");
  ::backtrace_symbols_fd(frames, count, fd);
}

void RestoreDefaultAndReraise(const int sig) {
  struct sigaction defaultAction {};
  defaultAction.sa_handler = SIG_DFL;
  sigemptyset(&defaultAction.sa_mask);
  defaultAction.sa_flags = 0;
  static_cast<void>(::sigaction(sig, &defaultAction, nullptr));
  sigset_t unblockSet{};
  sigemptyset(&unblockSet);
  sigaddset(&unblockSet, sig);
  static_cast<void>(::sigprocmask(SIG_UNBLOCK, &unblockSet, nullptr));
  static_cast<void>(::raise(sig));
  ::_exit(128 + (sig > 0 ? sig : 1));
}

bool WriteCrashReportToPath(const char* pathBuf, const int sig, const siginfo_t* info) {
  unsigned int openFlags =
      static_cast<unsigned int>(O_WRONLY) | static_cast<unsigned int>(O_CREAT) | static_cast<unsigned int>(O_TRUNC);
#ifdef O_CLOEXEC
  openFlags |= static_cast<unsigned int>(O_CLOEXEC);
#endif
  const int fd = ::open(pathBuf, static_cast<int>(openFlags), 0600);
  if (fd < 0) {
    return false;
  }
  WriteCrashHeader(fd, sig, info);
  WriteCrashBacktrace(fd);
  static_cast<void>(::fsync(fd));
  static_cast<void>(::close(fd));
  return true;
}

void SignalHandler(const int sig, siginfo_t* info, void* /*context*/) {
  if (g_in_handler.test_and_set(std::memory_order_acq_rel)) {
    ::_exit(128 + (sig > 0 ? sig : 1));
  }

  char pathBuf[kCrashDirBufferSize]{};
  BuildCrashFilePath(pathBuf, sizeof(pathBuf));
  static_cast<void>(WriteCrashReportToPath(pathBuf, sig, info));

  RestoreDefaultAndReraise(sig);
}

#endif

}  // namespace
#endif

bool CrashHandler::Install(const std::string& saveDataPath, const std::string& buildVersion) {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  static_cast<void>(saveDataPath);
  static_cast<void>(buildVersion);
  return false;
#else
  if (g_installed) {
    Uninstall();
  }
  if (saveDataPath.empty()) {
    return false;
  }

  const std::filesystem::path crashDir = std::filesystem::path(saveDataPath) / "crashes";
  if (!EnsureCrashDirectory(crashDir) || !PopulateStaticBuffers(crashDir, buildVersion)) {
    ClearStaticBuffers();
    return false;
  }

  g_in_handler.clear(std::memory_order_release);

#if defined(_WIN32)
  if (!PopulateWideCrashDir(crashDir)) {
    ClearStaticBuffers();
    return false;
  }
  g_dbghelp_module = LoadLibraryW(L"dbghelp.dll");
  if (g_dbghelp_module != nullptr) {
    g_minidump_write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
        reinterpret_cast<void*>(GetProcAddress(g_dbghelp_module, "MiniDumpWriteDump")));
  }
  g_prev_filter = SetUnhandledExceptionFilter(&UnhandledExceptionHandler);
  g_installed = true;
  return true;
#else
  g_image_slide = QueryImageSlide();

  // Pre-warm backtrace() so glibc does not lazily dlopen("libgcc_s.so.1") inside a signal handler.
  void* warmupFrames[1]{};
  static_cast<void>(::backtrace(warmupFrames, 1));

  stack_t altStack{};
  altStack.ss_sp = g_alt_stack;
  altStack.ss_size = kAltStackSize;
  altStack.ss_flags = 0;
  g_alt_stack_installed = ::sigaltstack(&altStack, &g_prev_alt_stack) == 0;

  struct sigaction action {};
  action.sa_sigaction = &SignalHandler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_ONSTACK | SA_SIGINFO;

  for (std::size_t i = 0; i < kCrashSignals.size(); ++i) {
    if (::sigaction(kCrashSignals[i], &action, &g_prev_actions[i]) != 0) {
      for (std::size_t j = 0; j < i; ++j) {
        static_cast<void>(::sigaction(kCrashSignals[j], &g_prev_actions[j], nullptr));
      }
      if (g_alt_stack_installed) {
        static_cast<void>(::sigaltstack(&g_prev_alt_stack, nullptr));
        g_alt_stack_installed = false;
      }
      ClearStaticBuffers();
      return false;
    }
  }

  g_installed = true;
  return true;
#endif
#endif
}

void CrashHandler::Uninstall() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return;
#else
  if (!g_installed) {
    return;
  }
#if defined(_WIN32)
  SetUnhandledExceptionFilter(g_prev_filter);
  g_prev_filter = nullptr;
  g_minidump_write_dump = nullptr;
  if (g_dbghelp_module != nullptr) {
    FreeLibrary(g_dbghelp_module);
    g_dbghelp_module = nullptr;
  }
  g_crash_dir_wide[0] = L'\0';
  g_crash_dir_wide_len = 0;
#else
  for (std::size_t i = 0; i < kCrashSignals.size(); ++i) {
    static_cast<void>(::sigaction(kCrashSignals[i], &g_prev_actions[i], nullptr));
  }
  if (g_alt_stack_installed) {
    static_cast<void>(::sigaltstack(&g_prev_alt_stack, nullptr));
    g_alt_stack_installed = false;
  }
  g_image_slide = 0;
#endif
  g_in_handler.clear(std::memory_order_release);
  ClearStaticBuffers();
  g_installed = false;
#endif
}

bool CrashHandler::IsInstalled() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return false;
#else
  return g_installed;
#endif
}

std::string CrashHandler::CrashDirectory() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return {};
#else
  if (!g_installed || g_crash_dir_len == 0) {
    return {};
  }
  return {g_crash_dir, g_crash_dir_len};
#endif
}

bool CrashHandler::WriteDiagnosticReport(const std::string& outPath, const int signalNumber, const void* faultAddress) {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__) || defined(_WIN32)
  static_cast<void>(outPath);
  static_cast<void>(signalNumber);
  static_cast<void>(faultAddress);
  return false;
#else
  char pathBuf[kCrashDirBufferSize]{};
  if (outPath.empty()) {
    if (!g_installed || g_crash_dir_len == 0) {
      return false;
    }
    BuildCrashFilePath(pathBuf, sizeof(pathBuf));
  } else {
    if (outPath.size() >= sizeof(pathBuf)) {
      return false;
    }
    std::memcpy(pathBuf, outPath.data(), outPath.size());
    pathBuf[outPath.size()] = '\0';
  }
  siginfo_t info{};
  info.si_addr = const_cast<void*>(faultAddress);
  return WriteCrashReportToPath(pathBuf, signalNumber, &info);
#endif
}

}  // namespace octarine
