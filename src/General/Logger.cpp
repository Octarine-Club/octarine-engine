#include "General/Logger.h"

#include <spdlog/logger.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <deque>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

#include "General/Utf8Path.h"

#if defined(__ANDROID__)
#include <spdlog/sinks/android_sink.h>
#else
#include <spdlog/sinks/stdout_color_sinks.h>
#endif

// iOS os_log sink is parked on the defer/ios branch pending an Apple Developer account.

namespace {

constexpr std::size_t kStartupRingBufferCapacity = 256;
constexpr const char* kMainStdoutPattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] %v";
constexpr const char* kLuaStdoutPattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] [lua] %v";
constexpr const char* kFileSinkPattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] [%n] %v";

std::mutex g_logger_mutex;
std::shared_ptr<spdlog::logger> g_main_logger;
std::shared_ptr<spdlog::logger> g_lua_logger;
spdlog::sink_ptr g_main_stdout_sink;
spdlog::sink_ptr g_lua_stdout_sink;
std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> g_ringbuffer_sink;
std::shared_ptr<spdlog::sinks::rotating_file_sink_mt> g_file_sink;
std::string g_log_file_path;

std::deque<Logger::HistoryEntry> g_history;
std::mutex g_history_mutex;
std::vector<Logger::ScriptError> g_script_errors;
std::uint64_t g_script_error_sequence = 0;
std::atomic<std::uint64_t> g_error_sequence{0};

#ifndef OCTARINE_SHIPPED
void PushHistory(const Logger::LogLevel level, const bool isLua, std::string text) {
  // Cap history to prevent unbounded growth from per-frame logging.
  constexpr size_t kMaxHistory = 1000;
  std::lock_guard<std::mutex> lock(g_history_mutex);
  if (g_history.size() >= kMaxHistory) {
    g_history.pop_front();
  }
  g_history.push_back(Logger::HistoryEntry{.level = level, .isLua = isLua, .text = std::move(text)});
}
#endif

// Parses log level string, returning spdlog::level::n_levels on invalid input.
spdlog::level::level_enum ParseLevelName(std::string name) {
  std::transform(name.begin(), name.end(), name.begin(),
                 [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  if (name == "trace") return spdlog::level::trace;
  if (name == "debug") return spdlog::level::debug;
  if (name == "info") return spdlog::level::info;
  if (name == "warn" || name == "warning") return spdlog::level::warn;
  if (name == "error" || name == "err") return spdlog::level::err;
  if (name == "critical" || name == "crit") return spdlog::level::critical;
  if (name == "off") return spdlog::level::off;
  return spdlog::level::n_levels;
}

spdlog::level::level_enum ResolveDefaultLevel() {
  spdlog::level::level_enum level = spdlog::level::info;
#ifdef OCTARINE_LOG_LEVEL_NAME
  const auto parsed = ParseLevelName(OCTARINE_LOG_LEVEL_NAME);
  if (parsed != spdlog::level::n_levels) {
    level = parsed;
  }
#endif
  return level;
}

std::shared_ptr<spdlog::logger> ActiveMainLogger() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_main_logger) {
    return g_main_logger;
  }
  return spdlog::default_logger();
}

std::shared_ptr<spdlog::logger> ActiveLuaLogger() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_lua_logger) {
    return g_lua_logger;
  }
  if (g_main_logger) {
    return g_main_logger;
  }
  return spdlog::default_logger();
}

std::shared_ptr<spdlog::logger> RebuildLoggerWithFileSink(const spdlog::logger& existing,
                                                          const spdlog::sink_ptr& ringSink,
                                                          const spdlog::sink_ptr& oldFileSink,
                                                          const spdlog::sink_ptr& newFileSink) {
  std::vector<spdlog::sink_ptr> sinks;
  sinks.reserve(existing.sinks().size() + 1);
  for (const auto& sink : existing.sinks()) {
    if (sink != ringSink && sink != oldFileSink) {
      sinks.push_back(sink);
    }
  }
  sinks.push_back(newFileSink);
  auto rebuilt = std::make_shared<spdlog::logger>(existing.name(), sinks.begin(), sinks.end());
  rebuilt->set_level(existing.level());
  rebuilt->flush_on(spdlog::level::warn);
  return rebuilt;
}

void DropExistingLoggersLocked() {
  if (g_main_logger) {
    g_main_logger->flush();
  }
  if (g_lua_logger) {
    g_lua_logger->flush();
  }
  spdlog::drop("octarine");
  spdlog::drop("lua");
  spdlog::drop("octarine-lua");
  g_main_logger.reset();
  g_lua_logger.reset();
  g_main_stdout_sink.reset();
  g_lua_stdout_sink.reset();
  g_ringbuffer_sink.reset();
  g_file_sink.reset();
  g_log_file_path.clear();
}

}  // namespace

void Logger::Init() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  DropExistingLoggersLocked();

#if defined(__ANDROID__)
  g_main_stdout_sink = std::make_shared<spdlog::sinks::android_sink_mt>("Octarine");
  g_lua_stdout_sink = std::make_shared<spdlog::sinks::android_sink_mt>("OctarineLua");
#else
  g_main_stdout_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
  g_lua_stdout_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
#endif
  g_main_stdout_sink->set_pattern(kMainStdoutPattern);
  g_lua_stdout_sink->set_pattern(kLuaStdoutPattern);

  g_ringbuffer_sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(kStartupRingBufferCapacity);
  g_ringbuffer_sink->set_level(spdlog::level::trace);

  const auto defaultLevel = ResolveDefaultLevel();
#ifdef OCTARINE_SHIPPED
  const auto stdoutLevel = spdlog::level::warn;
  const auto loggerLevel = std::min(defaultLevel, spdlog::level::info);
#else
  const auto stdoutLevel = defaultLevel;
  const auto loggerLevel = defaultLevel;
#endif
  g_main_stdout_sink->set_level(stdoutLevel);
  g_lua_stdout_sink->set_level(stdoutLevel);

  g_main_logger =
      std::make_shared<spdlog::logger>("octarine", spdlog::sinks_init_list{g_main_stdout_sink, g_ringbuffer_sink});
  g_lua_logger = std::make_shared<spdlog::logger>("lua", spdlog::sinks_init_list{g_lua_stdout_sink, g_ringbuffer_sink});

  g_main_logger->set_level(loggerLevel);
  g_lua_logger->set_level(loggerLevel);
  g_main_logger->flush_on(spdlog::level::warn);
  g_lua_logger->flush_on(spdlog::level::warn);

  spdlog::register_logger(g_main_logger);
  spdlog::register_logger(g_lua_logger);
  spdlog::set_default_logger(g_main_logger);
}

bool Logger::AttachFileSink(const std::string& saveDataPath, const std::size_t maxFileSize,
                            const std::size_t maxFiles) {
  if (saveDataPath.empty()) {
    Logger::Warn("Logger::AttachFileSink skipped: empty saveDataPath.");
    return false;
  }

  const std::filesystem::path logsDir = octarine::Utf8Path(saveDataPath) / "logs";
  std::error_code ec;
  std::filesystem::create_directories(logsDir, ec);
  if (ec) {
    Logger::Warn("Failed to create log directory '" + octarine::PathToUtf8(logsDir) + "': " + ec.message());
    return false;
  }

  const std::filesystem::path logFilePath = logsDir / "engine.log";
  const std::string logFileUtf8 = octarine::PathToUtf8(logFilePath);
  std::shared_ptr<spdlog::sinks::rotating_file_sink_mt> fileSink;
  try {
#if defined(_WIN32) && defined(SPDLOG_WCHAR_FILENAMES)
    fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(logFilePath.wstring(), maxFileSize, maxFiles);
#else
    fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(logFileUtf8, maxFileSize, maxFiles);
#endif
  } catch (const std::exception& ex) {
    Logger::Warn("Failed to open log file '" + logFileUtf8 + "': " + ex.what());
    return false;
  }

  fileSink->set_pattern(kFileSinkPattern);

  std::lock_guard<std::mutex> lock(g_logger_mutex);
  const auto currentLoggerLevel = g_main_logger ? g_main_logger->level() : spdlog::level::info;
  fileSink->set_level(std::min(currentLoggerLevel, spdlog::level::info));

  if (g_ringbuffer_sink) {
    const auto buffered = g_ringbuffer_sink->last_raw();
    for (const auto& entry : buffered) {
      if (fileSink->should_log(entry.level)) {
        fileSink->log(entry);
      }
    }
    fileSink->flush();
  }

  if (g_main_logger) {
    auto newMain = RebuildLoggerWithFileSink(*g_main_logger, g_ringbuffer_sink, g_file_sink, fileSink);
    spdlog::drop(newMain->name());
    spdlog::register_logger(newMain);
    spdlog::set_default_logger(newMain);
    g_main_logger = std::move(newMain);
  }
  if (g_lua_logger) {
    auto newLua = RebuildLoggerWithFileSink(*g_lua_logger, g_ringbuffer_sink, g_file_sink, fileSink);
    spdlog::drop(newLua->name());
    spdlog::register_logger(newLua);
    g_lua_logger = std::move(newLua);
  }

  g_ringbuffer_sink.reset();
  g_file_sink = std::move(fileSink);
  g_log_file_path = logFileUtf8;
  return true;
}

std::string Logger::GetLogFilePath() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  return g_log_file_path;
}

void Logger::Flush() {
  std::shared_ptr<spdlog::logger> mainLogger;
  std::shared_ptr<spdlog::logger> luaLogger;
  {
    std::lock_guard<std::mutex> lock(g_logger_mutex);
    mainLogger = g_main_logger;
    luaLogger = g_lua_logger;
  }
  if (mainLogger) {
    mainLogger->flush();
  }
  if (luaLogger) {
    luaLogger->flush();
  }
}

void Logger::Shutdown() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  DropExistingLoggersLocked();
}

void Logger::SetLevel(const std::string& level) {
  const auto parsed = ParseLevelName(level);
  if (parsed == spdlog::level::n_levels) {
    Logger::Warn("Unknown log level '" + level +
                 "' - expected trace|debug|info|warn|error|critical|off. Keeping current.");
    return;
  }
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_main_logger) {
    g_main_logger->set_level(parsed);
  }
  if (g_lua_logger) {
    g_lua_logger->set_level(parsed);
  }
  if (g_main_stdout_sink) {
    g_main_stdout_sink->set_level(parsed);
  }
  if (g_lua_stdout_sink) {
    g_lua_stdout_sink->set_level(parsed);
  }
  if (g_file_sink) {
    g_file_sink->set_level(parsed);
  }
}

void Logger::SetStdoutLevel(const std::string& level) {
  const auto parsed = ParseLevelName(level);
  if (parsed == spdlog::level::n_levels) {
    Logger::Warn("Unknown stdout log level '" + level +
                 "' - expected trace|debug|info|warn|error|critical|off. Keeping current.");
    return;
  }
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_main_stdout_sink) {
    g_main_stdout_sink->set_level(parsed);
  }
  if (g_lua_stdout_sink) {
    g_lua_stdout_sink->set_level(parsed);
  }
}

void Logger::Error(const std::string& message) {
  g_error_sequence.fetch_add(1, std::memory_order_relaxed);
  auto logger = ActiveMainLogger();
  if (!logger || !logger->should_log(spdlog::level::err)) {
    return;
  }
  logger->error(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Error, false, "[Error] " + message);
#endif
}

void Logger::Warn(const std::string& message) {
  auto logger = ActiveMainLogger();
  if (!logger || !logger->should_log(spdlog::level::warn)) {
    return;
  }
  logger->warn(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Warn, false, "[Warn] " + message);
#endif
}

void Logger::Info(const std::string& message) {
  auto logger = ActiveMainLogger();
  if (!logger || !logger->should_log(spdlog::level::info)) {
    return;
  }
  logger->info(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Info, false, "[Info] " + message);
#endif
}

void Logger::LogLua(const std::string& message) {
  auto logger = ActiveLuaLogger();
  if (!logger || !logger->should_log(spdlog::level::info)) {
    return;
  }
  logger->info(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Info, true, message);
#endif
}

void Logger::ErrorLua(const std::string& message) {
  g_error_sequence.fetch_add(1, std::memory_order_relaxed);
  auto logger = ActiveLuaLogger();
  if (logger && logger->should_log(spdlog::level::err)) {
    logger->error(message);
#ifndef OCTARINE_SHIPPED
    PushHistory(LogLevel::Error, true, "[Error] [Lua] " + message);
#endif
  }
  // Cap toast history ring buffer.
  constexpr size_t kMaxScriptErrors = 8;
  std::lock_guard<std::mutex> lock(g_history_mutex);
  g_script_errors.push_back({++g_script_error_sequence, message, std::chrono::steady_clock::now()});
  if (g_script_errors.size() > kMaxScriptErrors) {
    g_script_errors.erase(g_script_errors.begin());
  }
}

void Logger::WarnLua(const std::string& message) {
  auto logger = ActiveLuaLogger();
  if (!logger || !logger->should_log(spdlog::level::warn)) {
    return;
  }
  logger->warn(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Warn, true, "[Warn] [Lua] " + message);
#endif
}

void Logger::InfoLua(const std::string& message) {
  auto logger = ActiveLuaLogger();
  if (!logger || !logger->should_log(spdlog::level::info)) {
    return;
  }
  logger->info(message);
#ifndef OCTARINE_SHIPPED
  PushHistory(LogLevel::Info, true, "[Info] [Lua] " + message);
#endif
}

std::vector<std::string> Logger::GetHistory() {
  std::lock_guard<std::mutex> lock(g_history_mutex);
  std::vector<std::string> result;
  result.reserve(g_history.size());
  for (const auto& entry : g_history) {
    result.push_back(entry.text);
  }
  return result;
}

void Logger::ForEachHistory(const std::function<void(const std::string&)>& callback) {
  std::lock_guard<std::mutex> lock(g_history_mutex);
  for (const auto& entry : g_history) {
    callback(entry.text);
  }
}

void Logger::ForEachHistoryEntry(const std::function<void(const HistoryEntry&)>& callback) {
  std::lock_guard<std::mutex> lock(g_history_mutex);
  for (const auto& entry : g_history) {
    callback(entry);
  }
}

void Logger::ClearHistory() {
  std::lock_guard<std::mutex> lock(g_history_mutex);
  g_history.clear();
}

std::vector<Logger::ScriptError> Logger::RecentScriptErrors() {
  std::lock_guard<std::mutex> lock(g_history_mutex);
  return g_script_errors;
}

std::uint64_t Logger::ErrorSequence() noexcept { return g_error_sequence.load(std::memory_order_relaxed); }
