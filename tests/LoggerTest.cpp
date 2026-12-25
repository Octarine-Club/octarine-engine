// Unit tests for two-phase rotating file Logger:
//   1. Pre-file ringbuffer replay into <saveDataPath>/logs/engine.log.
//   2. Rotation file cap (<= 4 files: base engine.log + at most 3 rotated backups).
//   3. Info reaching file sink while stdout sink level is warn, with PAT-003 stdout format preserved.
//   4. AttachFileSink failure logs Warn (never Error), protecting PAT-003 error sequence checks.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "General/Logger.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;
namespace fs = std::filesystem;

namespace {

std::string ReadAllText(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

class ScopedStdoutCapture {
 public:
  explicit ScopedStdoutCapture(const fs::path& captureFile)
      : capture_path_(captureFile),
#if defined(_WIN32)
        saved_fd_(_dup(_fileno(stdout))) {
#else
        saved_fd_(::dup(STDOUT_FILENO)) {
#endif
    std::fflush(stdout);
#if defined(_WIN32)
    int fd = -1;
    static_cast<void>(
        _sopen_s(&fd, captureFile.string().c_str(), _O_CREAT | _O_WRONLY | _O_TRUNC, _SH_DENYNO, _S_IREAD | _S_IWRITE));
    if (saved_fd_ >= 0 && fd >= 0) {
      _dup2(fd, _fileno(stdout));
      active_ = true;
    }
    if (fd >= 0) {
      _close(fd);
    }
#else
    const int fd = ::open(captureFile.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (saved_fd_ >= 0 && fd >= 0) {
      ::dup2(fd, STDOUT_FILENO);
      active_ = true;
    }
    if (fd >= 0) {
      ::close(fd);
    }
#endif
  }

  ~ScopedStdoutCapture() { Restore(); }

  ScopedStdoutCapture(const ScopedStdoutCapture&) = delete;
  ScopedStdoutCapture& operator=(const ScopedStdoutCapture&) = delete;

  void Restore() {
    if (!active_) {
      return;
    }
    std::fflush(stdout);
#if defined(_WIN32)
    _dup2(saved_fd_, _fileno(stdout));
    _close(saved_fd_);
#else
    ::dup2(saved_fd_, STDOUT_FILENO);
    ::close(saved_fd_);
#endif
    saved_fd_ = -1;
    active_ = false;
  }

  [[nodiscard]] bool IsActive() const noexcept { return active_; }
  [[nodiscard]] std::string ReadCaptured() const { return ReadAllText(capture_path_); }

 private:
  fs::path capture_path_;
  int saved_fd_ = -1;
  bool active_ = false;
};

void TestRingbufferReplay(const fs::path& rootDir) {
  const fs::path saveDir = rootDir / "replay_case";
  Logger::Shutdown();
  Logger::Init();

  Logger::Info("pre_file_info_marker_01");
  Logger::Warn("pre_file_warn_marker_02");
  Logger::InfoLua("pre_file_lua_marker_03");

  const bool attached = Logger::AttachFileSink(saveDir.string());
  Check(attached, "AttachFileSink succeeds on valid saveDataPath");

  const fs::path expectedPath = saveDir / "logs" / "engine.log";
  CheckEq(Logger::GetLogFilePath(), expectedPath.string(), "GetLogFilePath reports <saveDataPath>/logs/engine.log");

  Logger::Info("post_file_info_marker_04");
  Logger::Flush();

  const std::string logContents = ReadAllText(expectedPath);
  Check(logContents.find("pre_file_info_marker_01") != std::string::npos,
        "pre-file Info message replayed into engine.log");
  Check(logContents.find("pre_file_warn_marker_02") != std::string::npos,
        "pre-file Warn message replayed into engine.log");
  Check(logContents.find("pre_file_lua_marker_03") != std::string::npos,
        "pre-file InfoLua message replayed into engine.log");
  Check(logContents.find("post_file_info_marker_04") != std::string::npos,
        "post-file Info message written into engine.log");
}

void TestRotationCap(const fs::path& rootDir) {
  const fs::path saveDir = rootDir / "rotation_case";
  Logger::Shutdown();
  Logger::Init();

  const bool attached = Logger::AttachFileSink(saveDir.string(), /*maxFileSize=*/1024U, /*maxFiles=*/3U);
  Check(attached, "AttachFileSink succeeds with custom rotation cap");

  const std::string payload(120, 'R');
  for (int i = 0; i < 160; ++i) {
    Logger::Info("rot_" + std::to_string(i) + "_" + payload);
  }
  Logger::Flush();

  std::size_t fileCount = 0;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(saveDir / "logs", ec)) {
    if (entry.is_regular_file()) {
      ++fileCount;
    }
  }
  Check(fileCount >= 2U, "log rotation produced rotated backup files");
  Check(fileCount <= 4U, "log rotation enforces <= 4 total files (base + 3 rotated)");
}

void TestStdoutWarnFilterAndPat003Format(const fs::path& rootDir) {
  const fs::path saveDir = rootDir / "stdout_filter_case";
  const fs::path captureFile = rootDir / "stdout_capture.txt";
  std::error_code ec;
  fs::create_directories(rootDir, ec);

  std::string capturedStdout;
  bool captureActive = false;
  {
    ScopedStdoutCapture capture(captureFile);
    captureActive = capture.IsActive();
    Logger::Shutdown();
    Logger::Init();
    Logger::SetStdoutLevel("warn");
    static_cast<void>(Logger::AttachFileSink(saveDir.string()));

    Logger::Info("file_only_info_marker_77");
    Logger::InfoLua("file_only_lua_info_marker_78");
    Logger::Warn("pat003_warn_marker_79");
    Logger::WarnLua("pat003_lua_warn_marker_80");
    Logger::Flush();
    std::fflush(stdout);
    capture.Restore();
    capturedStdout = capture.ReadCaptured();
  }

  const std::string fileContents = ReadAllText(saveDir / "logs" / "engine.log");
  Check(fileContents.find("file_only_info_marker_77") != std::string::npos,
        "Info reaches file sink while stdout sink level is warn");
  Check(fileContents.find("file_only_lua_info_marker_78") != std::string::npos,
        "InfoLua reaches file sink while stdout sink level is warn");

  if (captureActive) {
    Check(capturedStdout.find("file_only_info_marker_77") == std::string::npos,
          "Info is filtered out of stdout when stdout sink level is warn");
    Check(capturedStdout.find("file_only_lua_info_marker_78") == std::string::npos,
          "InfoLua is filtered out of stdout when stdout sink level is warn");
    Check(capturedStdout.find("] [warning] pat003_warn_marker_79") != std::string::npos,
          "PAT-003 main stdout pattern preserved");
    Check(capturedStdout.find("] [warning] [lua] pat003_lua_warn_marker_80") != std::string::npos,
          "PAT-003 lua stdout pattern preserved");
  }
}

void TestAttachFailureDoesNotEmitError(const fs::path& rootDir) {
  const fs::path blockedDir = rootDir / "blocked_logs_case";
  std::error_code ec;
  fs::create_directories(blockedDir, ec);
  {
    // Place a regular file at <blockedDir>/logs so creating directory <blockedDir>/logs fails.
    std::ofstream blocker(blockedDir / "logs", std::ios::binary | std::ios::trunc);
    blocker << "not a directory";
  }

  Logger::Shutdown();
  Logger::Init();
  const auto errBefore = Logger::ErrorSequence();
  const bool attached = Logger::AttachFileSink(blockedDir.string());
  Check(!attached, "AttachFileSink returns false when logs directory cannot be created");
  CheckEq(Logger::ErrorSequence(), errBefore, "AttachFileSink failure logs Warn and never increments ErrorSequence");
}

}  // namespace

OCTARINE_TEST_SUITE(LoggerTest) {
  const fs::path rootDir = fs::temp_directory_path() / "octarine-logger-test";
  std::error_code ec;
  fs::remove_all(rootDir, ec);
  fs::create_directories(rootDir, ec);

  TestRingbufferReplay(rootDir);
  TestRotationCap(rootDir);
  TestStdoutWarnFilterAndPat003Format(rootDir);
  TestAttachFailureDoesNotEmitError(rootDir);

  Logger::Shutdown();
  Logger::Init();
  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
}
