#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class Logger {
 public:
  static constexpr std::size_t kDefaultMaxFileSizeBytes = std::size_t{5} * std::size_t{1024} * std::size_t{1024};
  static constexpr std::size_t kDefaultMaxRotatedFiles = 3U;

  enum class LogLevel : std::uint8_t { Info, Warn, Error };

  struct HistoryEntry {
    LogLevel level = LogLevel::Info;
    bool isLua = false;
    std::string text;
  };

  // Captured Lua script error for debug toast notifications.
  struct ScriptError {
    std::uint64_t sequence{};
    std::string message;
    std::chrono::steady_clock::time_point when{};
  };

 public:
  static void Init();
  // Attaches a shared rotating file sink at <saveDataPath>/logs/engine.log and replays
  // pre-file startup ringbuffer entries into it. Logs Logger::Warn (never Error) on failure.
  static bool AttachFileSink(const std::string& saveDataPath, std::size_t maxFileSize = kDefaultMaxFileSizeBytes,
                             std::size_t maxFiles = kDefaultMaxRotatedFiles);
  static std::string GetLogFilePath();
  static void Flush();
  static void Shutdown();

  // Sets runtime log level (trace|debug|info|warn|error|critical|off).
  static void SetLevel(const std::string& level);
  // Sets console/stdout sink level independently (trace|debug|info|warn|error|critical|off).
  static void SetStdoutLevel(const std::string& level);
  static void Error(const std::string& message);
  static void Warn(const std::string& message);
  static void Info(const std::string& message);
  static void LogLua(const std::string& message);
  static void ErrorLua(const std::string& message);
  static void WarnLua(const std::string& message);
  static void InfoLua(const std::string& message);

  static std::vector<std::string> GetHistory();
  static void ForEachHistory(const std::function<void(const std::string&)>& callback);
  static void ForEachHistoryEntry(const std::function<void(const HistoryEntry&)>& callback);
  static void ClearHistory();

  // Returns snapshot of recent script errors for debug overlay.
  static std::vector<ScriptError> RecentScriptErrors();

  // Monotonic count of all Logger::Error and Logger::ErrorLua calls.
  static std::uint64_t ErrorSequence() noexcept;
};
