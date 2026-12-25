#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

struct SDL_Renderer;

namespace octarine {

// Registry singleton hook registered by FrameLoop so octarine_lua can schedule shipped-safe
// deferred next-frame screenshots without creating a link dependency on octarine_engine.
struct SafeScreenshotRequester {
  using Callback = std::function<void(bool, const std::string&)>;
  std::function<bool(const std::string& saveDataPath, const std::string& relativeSubpath, Callback onComplete)> request;
};

struct DiagnosticRuntimeInfo {
  std::string engineVersion{};
  std::string gameTitle{};
  std::string platform{};
  std::string rendererName{};
  std::string videoDriver{};
  bool isGpuRenderer = false;
  bool isShipped = false;
  bool isHeadless = false;
  int windowWidth = 0;
  int windowHeight = 0;
  int cpuCores = 0;
  int systemRamMb = 0;
  std::uint64_t residentMemoryBytes = 0;
};

struct DiagnosticBundleOptions {
  std::string saveDataPath{};
  std::string screenshotPath{};
  std::string gameMetadataJson{};
  DiagnosticRuntimeInfo runtimeInfo{};
  std::size_t maxLogFiles = 5;
  std::size_t maxCrashFiles = 5;
  std::size_t maxFileBytes = 8ULL * 1024ULL * 1024ULL;
  bool flushLogger = true;
  bool deleteScreenshotAfterBundle = false;
};

struct DiagnosticBundleResult {
  bool ok = false;
  std::string bundlePath{};
  std::string error{};
  std::vector<std::string> includedEntries{};
};

// Redacts OS home/username paths ($HOME, USERPROFILE, /Users/<name>, /home/<name>,
// C:\Users\<name>, C:/Users/<name>, and JSON-escaped C:\\Users\\<name>) to "<HOME>".
[[nodiscard]] std::string ScrubPii(std::string_view input);

// Populates platform, CPU, memory, and SDL renderer/driver fields for runtime_info.json.
[[nodiscard]] DiagnosticRuntimeInfo CollectDiagnosticRuntimeInfo(SDL_Renderer* sdlRenderer = nullptr,
                                                                 const std::string& gameTitle = "",
                                                                 bool isHeadless = false, int windowWidth = 0,
                                                                 int windowHeight = 0);

// Assembles a PII-scrubbed diagnostic zip at <saveDataPath>/diagnostics/diagnostic_<timestamp>.zip.
// Includes rotating logs, recent crash text summaries, user_settings.ini, runtime_info.json,
// optional game_metadata.json, and optional screenshot.png. Never includes save_profile.sav,
// telemetry_identity.json, or auth/identity token files.
[[nodiscard]] DiagnosticBundleResult BuildDiagnosticBundle(const DiagnosticBundleOptions& options);

}  // namespace octarine
