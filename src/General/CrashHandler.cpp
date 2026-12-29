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
#include <type_traits>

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

#if defined(_WIN32)
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
#else
constexpr std::size_t kAltStackSize = 65536;
constexpr int kMaxBacktraceFrames = 64;
constexpr std::array<int, 5> kCrashSignals = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
#endif

struct CrashState {
  char crash_dir[kCrashDirBufferSize]{};
  std::size_t crash_dir_len{0};
  char build_version[kBuildVersionBufferSize]{};
  std::size_t build_version_len{0};
  bool installed{false};
  std::atomic_flag in_handler{};
#if defined(_WIN32)
  wchar_t crash_dir_wide[kCrashDirBufferSize]{};
  std::size_t crash_dir_wide_len{0};
  LPTOP_LEVEL_EXCEPTION_FILTER prev_filter{nullptr};
  HMODULE dbghelp_module{nullptr};
  MiniDumpWriteDumpFn minidump_write_dump{nullptr};
#else
  alignas(16) unsigned char alt_stack[kAltStackSize]{};
  stack_t prev_alt_stack{};
  bool alt_stack_installed{false};
  struct sigaction prev_actions[kCrashSignals.size()]{};
  std::uintptr_t image_slide{0};
#endif
};

static_assert(std::is_trivially_destructible_v<CrashState>,
              "CrashState must be trivially destructible for async-signal-safe storage");

CrashState& State() noexcept {
  // Constant-initialized (constinit) static storage: zero runtime init guard and zero
  // dynamic initialization, safe to read/write inside POSIX signal handlers.
  constinit static CrashState state{};
  return state;
}

void ClearStaticBuffers() {
  auto& state = State();
  state.crash_dir[0] = '\0';
  state.crash_dir_len = 0;
  state.build_version[0] = '\0';
  state.build_version_len = 0;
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

  auto& state = State();
  std::memcpy(state.crash_dir, dirStr.data(), dirStr.size());
  state.crash_dir[dirStr.size()] = '\0';
  state.crash_dir_len = dirStr.size();

  const std::string effectiveVersion = buildVersion.empty() ? std::string("unknown") : buildVersion;
  const std::size_t copyLen =
      effectiveVersion.size() < (kBuildVersionBufferSize - 1) ? effectiveVersion.size() : (kBuildVersionBufferSize - 1);
  std::memcpy(state.build_version, effectiveVersion.data(), copyLen);
  state.build_version[copyLen] = '\0';
  state.build_version_len = copyLen;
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
  auto& state = State();
  std::memcpy(state.crash_dir_wide, wideDir.data(), wideDir.size() * sizeof(wchar_t));
  state.crash_dir_wide[wideDir.size()] = L'\0';
  state.crash_dir_wide_len = wideDir.size();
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
  if (value == 0) {
    digits[count++] = L'0';
  } else {
    while (value != 0 && count < sizeof(digits) / sizeof(digits[0])) {
      digits[count++] = static_cast<wchar_t>(L'0' + (value % 10));
      value /= 10;
    }
  }
  while (count > 0 && offset + 1 < capacity) {
    dst[offset++] = digits[--count];
  }
  dst[offset] = L'\0';
  return offset;
}

LONG WINAPI UnhandledExceptionHandler(EXCEPTION_POINTERS* exceptionPointers) {
  auto& state = State();
  if (state.in_handler.test_and_set(std::memory_order_acq_rel)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  const std::uint64_t fileTime = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  const std::uint64_t unixSeconds =
      fileTime > 116444736000000000ULL ? (fileTime - 116444736000000000ULL) / 10000000ULL : 0;

  wchar_t dumpPath[kCrashDirBufferSize]{};
  std::size_t pos = 0;
  if (state.crash_dir_wide_len + kFilenameReserveBytes < kCrashDirBufferSize) {
    std::memcpy(dumpPath, state.crash_dir_wide, state.crash_dir_wide_len * sizeof(wchar_t));
    pos = state.crash_dir_wide_len;
    dumpPath[pos] = L'\0';
  }
  pos = AppendWideAscii(dumpPath, pos, kCrashDirBufferSize, L"crash_");
  pos = AppendWideUint(dumpPath, pos, kCrashDirBufferSize, unixSeconds);
  pos = AppendWideAscii(dumpPath, pos, kCrashDirBufferSize, L".dmp");

  HANDLE dumpFile =
      CreateFileW(dumpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (dumpFile != INVALID_HANDLE_VALUE) {
    if (state.minidump_write_dump != nullptr) {
      MINIDUMP_EXCEPTION_INFORMATION mei{};
      mei.ThreadId = GetCurrentThreadId();
      mei.ExceptionPointers = exceptionPointers;
      mei.ClientPointers = FALSE;
      const auto dumpType =
          static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
      state.minidump_write_dump(GetCurrentProcess(), GetCurrentProcessId(), dumpFile, dumpType, &mei, nullptr, nullptr);
    }
    CloseHandle(dumpFile);
  }

  return EXCEPTION_CONTINUE_SEARCH;
}

#else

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
  if (value == 0) {
    digits[count++] = '0';
  } else {
    while (value != 0 && count < sizeof(digits)) {
      digits[count++] = static_cast<char>('0' + (value % 10));
      value /= 10;
    }
  }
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
  if (value == 0) {
    digits[count++] = '0';
  } else {
    while (value != 0 && count < sizeof(digits)) {
      digits[count++] = kHexDigits[value & 0xFU];
      value >>= 4U;
    }
  }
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
  const auto& state = State();
  std::size_t pos = 0;
  if (state.crash_dir_len + kFilenameReserveBytes < capacity) {
    std::memcpy(outPath, state.crash_dir, state.crash_dir_len);
    pos = state.crash_dir_len;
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

void WriteCrashHeader(const int fd, const int sig, const void* faultAddress) {
  const auto& state = State();
  char buf[512]{};
  std::size_t pos = 0;
  pos = AppendCStr(buf, pos, sizeof(buf), "build_version: ");
  if (state.build_version_len > 0) {
    pos = AppendCStr(buf, pos, sizeof(buf), state.build_version);
  }
  pos = AppendCStr(buf, pos, sizeof(buf), "\nsignal: ");
  pos = AppendCStr(buf, pos, sizeof(buf), SignalName(sig));
  pos = AppendCStr(buf, pos, sizeof(buf), " (");
  pos = AppendUintDec(buf, pos, sizeof(buf), sig > 0 ? static_cast<std::uint64_t>(sig) : 0);
  pos = AppendCStr(buf, pos, sizeof(buf), ")\nsi_addr: ");
  const std::uintptr_t faultAddr = faultAddress != nullptr ? reinterpret_cast<std::uintptr_t>(faultAddress) : 0;
  pos = AppendUintHex(buf, pos, sizeof(buf), faultAddr);
  pos = AppendCStr(buf, pos, sizeof(buf), "\nimage_slide: ");
  pos = AppendUintHex(buf, pos, sizeof(buf), state.image_slide);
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

bool WriteCrashReportToPath(const char* pathBuf, const int sig, const void* faultAddress) {
  unsigned int openFlags =
      static_cast<unsigned int>(O_WRONLY) | static_cast<unsigned int>(O_CREAT) | static_cast<unsigned int>(O_TRUNC);
#ifdef O_CLOEXEC
  openFlags |= static_cast<unsigned int>(O_CLOEXEC);
#endif
  const int fd = ::open(pathBuf, static_cast<int>(openFlags), 0600);
  if (fd < 0) {
    return false;
  }
  WriteCrashHeader(fd, sig, faultAddress);
  WriteCrashBacktrace(fd);
  static_cast<void>(::fsync(fd));
  static_cast<void>(::close(fd));
  return true;
}

void SignalHandler(const int sig, siginfo_t* info, void* /*context*/) {
  if (State().in_handler.test_and_set(std::memory_order_acq_rel)) {
    ::_exit(128 + (sig > 0 ? sig : 1));
  }

  char pathBuf[kCrashDirBufferSize]{};
  BuildCrashFilePath(pathBuf, sizeof(pathBuf));
  const void* faultAddress = info != nullptr ? info->si_addr : nullptr;
  static_cast<void>(WriteCrashReportToPath(pathBuf, sig, faultAddress));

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
  auto& state = State();
  if (state.installed) {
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

  state.in_handler.clear(std::memory_order_release);

#if defined(_WIN32)
  if (!PopulateWideCrashDir(crashDir)) {
    ClearStaticBuffers();
    return false;
  }
  state.dbghelp_module = LoadLibraryW(L"dbghelp.dll");
  if (state.dbghelp_module != nullptr) {
    state.minidump_write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
        reinterpret_cast<void*>(GetProcAddress(state.dbghelp_module, "MiniDumpWriteDump")));
  }
  state.prev_filter = SetUnhandledExceptionFilter(&UnhandledExceptionHandler);
  state.installed = true;
  return true;
#else
  state.image_slide = QueryImageSlide();

  // Pre-warm backtrace() so glibc does not lazily dlopen("libgcc_s.so.1") inside a signal handler.
  void* warmupFrames[1]{};
  static_cast<void>(::backtrace(warmupFrames, 1));

  stack_t altStack{};
  altStack.ss_sp = state.alt_stack;
  altStack.ss_size = kAltStackSize;
  altStack.ss_flags = 0;
  state.alt_stack_installed = ::sigaltstack(&altStack, &state.prev_alt_stack) == 0;

  struct sigaction action {};
  action.sa_sigaction = &SignalHandler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_ONSTACK | SA_SIGINFO;

  for (std::size_t i = 0; i < kCrashSignals.size(); ++i) {
    if (::sigaction(kCrashSignals[i], &action, &state.prev_actions[i]) != 0) {
      for (std::size_t j = 0; j < i; ++j) {
        static_cast<void>(::sigaction(kCrashSignals[j], &state.prev_actions[j], nullptr));
      }
      if (state.alt_stack_installed) {
        static_cast<void>(::sigaltstack(&state.prev_alt_stack, nullptr));
        state.alt_stack_installed = false;
      }
      ClearStaticBuffers();
      return false;
    }
  }

  state.installed = true;
  return true;
#endif
#endif
}

void CrashHandler::Uninstall() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return;
#else
  auto& state = State();
  if (!state.installed) {
    return;
  }
#if defined(_WIN32)
  SetUnhandledExceptionFilter(state.prev_filter);
  state.prev_filter = nullptr;
  state.minidump_write_dump = nullptr;
  if (state.dbghelp_module != nullptr) {
    FreeLibrary(state.dbghelp_module);
    state.dbghelp_module = nullptr;
  }
  state.crash_dir_wide[0] = L'\0';
  state.crash_dir_wide_len = 0;
#else
  for (std::size_t i = 0; i < kCrashSignals.size(); ++i) {
    static_cast<void>(::sigaction(kCrashSignals[i], &state.prev_actions[i], nullptr));
  }
  if (state.alt_stack_installed) {
    static_cast<void>(::sigaltstack(&state.prev_alt_stack, nullptr));
    state.alt_stack_installed = false;
  }
  state.image_slide = 0;
#endif
  state.in_handler.clear(std::memory_order_release);
  ClearStaticBuffers();
  state.installed = false;
#endif
}

bool CrashHandler::IsInstalled() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return false;
#else
  return State().installed;
#endif
}

std::string CrashHandler::CrashDirectory() {
#if defined(OCTARINE_CRASH_HANDLER_DISABLED_BY_SANITIZER) || defined(__ANDROID__)
  return {};
#else
  const auto& state = State();
  if (!state.installed || state.crash_dir_len == 0) {
    return {};
  }
  return {state.crash_dir, state.crash_dir_len};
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
    const auto& state = State();
    if (!state.installed || state.crash_dir_len == 0) {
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
  return WriteCrashReportToPath(pathBuf, signalNumber, faultAddress);
#endif
}

}  // namespace octarine
