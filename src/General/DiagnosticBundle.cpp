#include "General/DiagnosticBundle.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/SystemMemory.h"
#include "General/Utf8Path.h"
#include "General/ZipWriter.h"

namespace octarine {

namespace {

constexpr std::string_view kHomePlaceholder = "<HOME>";

bool IsUsernameTerminator(const char ch) noexcept {
  const auto c = static_cast<unsigned char>(ch);
  return c <= 0x20U || ch == '/' || ch == '\\' || ch == '"' || ch == '\'' || ch == ')' || ch == ']' || ch == '}' ||
         ch == ',' || ch == ';' || ch == ':' || ch == '<' || ch == '>';
}

bool MatchCaseInsensitive(std::string_view text, std::size_t pos, std::string_view pattern) noexcept {
  if (pos + pattern.size() > text.size()) {
    return false;
  }
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    const auto a = static_cast<unsigned char>(text[pos + i]);
    const auto b = static_cast<unsigned char>(pattern[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

std::string ReplaceAll(std::string_view text, std::string_view needle, std::string_view replacement,
                       const bool caseInsensitive) {
  if (needle.empty() || text.size() < needle.size()) {
    return std::string(text);
  }
  std::string out;
  out.reserve(text.size());
  std::size_t pos = 0;
  while (pos < text.size()) {
    std::size_t found = std::string_view::npos;
    if (!caseInsensitive) {
      found = text.find(needle, pos);
    } else {
      for (std::size_t i = pos; i + needle.size() <= text.size(); ++i) {
        if (MatchCaseInsensitive(text, i, needle)) {
          found = i;
          break;
        }
      }
    }
    if (found == std::string_view::npos) {
      out.append(text.substr(pos));
      break;
    }
    out.append(text.substr(pos, found - pos));
    out.append(replacement);
    pos = found + needle.size();
  }
  return out;
}

void ReplaceEnvHome(std::string& text, const char* envName, const bool caseInsensitive) {
  const std::string raw = GetEnvVar(envName);
  if (raw.size() <= 1U) {
    return;
  }
  std::string trimmed = raw;
  while (trimmed.size() > 1U && (trimmed.back() == '/' || trimmed.back() == '\\')) {
    trimmed.pop_back();
  }
  text = ReplaceAll(text, trimmed, kHomePlaceholder, caseInsensitive);

  std::string forwardSlash = trimmed;
  std::replace(forwardSlash.begin(), forwardSlash.end(), '\\', '/');
  if (forwardSlash != trimmed) {
    text = ReplaceAll(text, forwardSlash, kHomePlaceholder, caseInsensitive);
  }

  std::string jsonEscaped;
  jsonEscaped.reserve(trimmed.size() + 8U);
  for (const char ch : trimmed) {
    if (ch == '\\') {
      jsonEscaped.append("\\\\");
    } else {
      jsonEscaped.push_back(ch);
    }
  }
  if (jsonEscaped != trimmed) {
    text = ReplaceAll(text, jsonEscaped, kHomePlaceholder, caseInsensitive);
  }
}

std::size_t MatchUserHomePrefix(std::string_view text, std::size_t pos) noexcept {
  if (pos >= text.size()) {
    return 0U;
  }
  const std::string_view tail(text.data() + pos, text.size() - pos);
  if (tail.starts_with("/Users/")) {
    return 7U;
  }
  if (tail.starts_with("/home/")) {
    return 6U;
  }
  if (pos + 9U <= text.size() && std::isalpha(static_cast<unsigned char>(text[pos])) != 0 && text[pos + 1] == ':') {
    if (MatchCaseInsensitive(text, pos + 2, R"(\\Users\\)")) {
      return 11U;
    }
    if (MatchCaseInsensitive(text, pos + 2, "\\Users\\") || MatchCaseInsensitive(text, pos + 2, "/Users/")) {
      return 9U;
    }
  }
  return 0U;
}

std::string ScrubPathPatterns(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const std::size_t prefixLen = MatchUserHomePrefix(text, i);
    if (prefixLen > 0U && i + prefixLen < text.size() && !IsUsernameTerminator(text[i + prefixLen])) {
      std::size_t nameEnd = i + prefixLen;
      while (nameEnd < text.size() && !IsUsernameTerminator(text[nameEnd])) {
        ++nameEnd;
      }
      out.append(kHomePlaceholder);
      i = nameEnd;
      continue;
    }
    out.push_back(text[i]);
    ++i;
  }
  return out;
}

std::string ToLowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return out;
}

bool IsSensitiveFilename(std::string_view filename) {
  const std::string lower = ToLowerAscii(filename);
  if (lower == "save_profile.sav" || lower == "telemetry_identity.json") {
    return true;
  }
  if (lower.ends_with(".sav")) {
    return true;
  }
  return lower.find("token") != std::string::npos || lower.find("auth") != std::string::npos ||
         lower.find("secret") != std::string::npos || lower.find("credential") != std::string::npos ||
         lower.find("identity") != std::string::npos;
}

bool IsAllowedCrashSummaryExtension(std::string_view filename) {
  const std::string lower = ToLowerAscii(filename);
  return lower.ends_with(".txt") || lower.ends_with(".log") || lower.ends_with(".json");
}

bool ReadRegularFileBounded(const std::filesystem::path& path, std::size_t maxBytes, std::string& outBytes) {
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
    return false;
  }
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size > maxBytes) {
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  outBytes.resize(static_cast<std::size_t>(size));
  if (size > 0) {
    in.read(outBytes.data(), static_cast<std::streamsize>(size));
    if (!in && !in.eof()) {
      outBytes.clear();
      return false;
    }
    outBytes.resize(static_cast<std::size_t>(in.gcount()));
  }
  return true;
}

bool IsEligibleDiagnosticFile(const std::filesystem::path& path, const bool crashSummaryFilter) {
  std::error_code itemEc;
  const auto st = std::filesystem::symlink_status(path, itemEc);
  if (itemEc || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
    return false;
  }
  const std::string fname = PathToUtf8(path.filename());
  if (IsSensitiveFilename(fname)) {
    return false;
  }
  return !crashSummaryFilter || IsAllowedCrashSummaryExtension(fname);
}

std::vector<std::filesystem::path> CollectNewestFiles(const std::filesystem::path& dir, std::size_t maxFiles,
                                                      bool crashSummaryFilter) {
  std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> items;
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
    return {};
  }
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!IsEligibleDiagnosticFile(entry.path(), crashSummaryFilter)) {
      continue;
    }
    std::error_code itemEc;
    const auto mtime = std::filesystem::last_write_time(entry.path(), itemEc);
    items.emplace_back(itemEc ? std::filesystem::file_time_type::min() : mtime, entry.path());
  }
  std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first > b.first;
    return PathToUtf8(a.second.filename()) < PathToUtf8(b.second.filename());
  });
  std::vector<std::filesystem::path> result;
  const std::size_t count = std::min(maxFiles, items.size());
  result.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    result.push_back(std::move(items[i].second));
  }
  return result;
}

std::string EscapeJsonString(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8U);
  for (const char ch : input) {
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default: {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20U) {
          std::ostringstream hex;
          hex << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(byte);
          out.append(hex.str());
        } else {
          out.push_back(ch);
        }
        break;
      }
    }
  }
  return out;
}

std::string SerializeRuntimeInfoJson(const DiagnosticRuntimeInfo& info) {
  std::ostringstream os;
  os << "{\n"
     << R"(  "engine_version": ")" << EscapeJsonString(info.engineVersion) << "\",\n"
     << R"(  "game_title": ")" << EscapeJsonString(info.gameTitle) << "\",\n"
     << R"(  "platform": ")" << EscapeJsonString(info.platform) << "\",\n"
     << R"(  "renderer_name": ")" << EscapeJsonString(info.rendererName) << "\",\n"
     << R"(  "video_driver": ")" << EscapeJsonString(info.videoDriver) << "\",\n"
     << "  \"is_gpu_renderer\": " << (info.isGpuRenderer ? "true" : "false") << ",\n"
     << "  \"is_shipped\": " << (info.isShipped ? "true" : "false") << ",\n"
     << "  \"is_headless\": " << (info.isHeadless ? "true" : "false") << ",\n"
     << "  \"window_width\": " << info.windowWidth << ",\n"
     << "  \"window_height\": " << info.windowHeight << ",\n"
     << "  \"cpu_cores\": " << info.cpuCores << ",\n"
     << "  \"system_ram_mb\": " << info.systemRamMb << ",\n"
     << "  \"resident_memory_bytes\": " << info.residentMemoryBytes << "\n"
     << "}\n";
  return os.str();
}

std::string MakeTimestampString() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tmBuf{};
#if defined(_WIN32)
  localtime_s(&tmBuf, &tt);
#else
  localtime_r(&tt, &tmBuf);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmBuf);
  return {buf};
}

std::filesystem::path ChooseUniqueBundlePath(const std::filesystem::path& diagnosticsDir) {
  const std::string stamp = MakeTimestampString();
  std::error_code ec;
  std::filesystem::path candidate = diagnosticsDir / Utf8Path("diagnostic_" + stamp + ".zip");
  for (int suffix = 1; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
    candidate = diagnosticsDir / Utf8Path("diagnostic_" + stamp + "_" + std::to_string(suffix) + ".zip");
  }
  return candidate;
}

void AddScrubbedDirectoryEntries(ZipWriter& zip, const std::filesystem::path& dir, std::string_view zipPrefix,
                                 std::size_t maxFiles, std::size_t maxFileBytes, bool crashSummaryFilter,
                                 std::vector<std::string>& includedEntries) {
  const auto files = CollectNewestFiles(dir, maxFiles, crashSummaryFilter);
  for (const auto& filePath : files) {
    std::string raw;
    if (!ReadRegularFileBounded(filePath, maxFileBytes, raw)) {
      continue;
    }
    const std::string entryName = std::string(zipPrefix) + PathToUtf8(filePath.filename());
    const std::string scrubbed = ScrubPii(raw);
    if (zip.AddString(entryName, scrubbed)) {
      includedEntries.push_back(entryName);
    }
  }
}

void AddOptionalBundleArtifacts(ZipWriter& zip, const std::filesystem::path& saveRoot,
                                const DiagnosticBundleOptions& options, std::vector<std::string>& includedEntries) {
  std::string settingsRaw;
  if (ReadRegularFileBounded(saveRoot / "user_settings.ini", options.maxFileBytes, settingsRaw) &&
      zip.AddString("user_settings.ini", ScrubPii(settingsRaw))) {
    includedEntries.emplace_back("user_settings.ini");
  }

  const std::string runtimeJson = ScrubPii(SerializeRuntimeInfoJson(options.runtimeInfo));
  if (zip.AddString("runtime_info.json", runtimeJson)) {
    includedEntries.emplace_back("runtime_info.json");
  }

  if (!options.gameMetadataJson.empty() && zip.AddString("game_metadata.json", ScrubPii(options.gameMetadataJson))) {
    includedEntries.emplace_back("game_metadata.json");
  }

  if (!options.screenshotPath.empty()) {
    const std::filesystem::path shotPath = Utf8Path(options.screenshotPath);
    std::string pngBytes;
    if (ReadRegularFileBounded(shotPath, options.maxFileBytes, pngBytes) &&
        zip.AddBytes("screenshot.png", pngBytes.data(), pngBytes.size())) {
      includedEntries.emplace_back("screenshot.png");
    }
    if (options.deleteScreenshotAfterBundle) {
      std::error_code removeEc;
      std::filesystem::remove(shotPath, removeEc);
    }
  }
}

}  // namespace

std::string ScrubPii(std::string_view input) {
  if (input.empty()) {
    return {};
  }
  std::string scrubbed(input);
  ReplaceEnvHome(scrubbed, "HOME", false);
  ReplaceEnvHome(scrubbed, "USERPROFILE", true);
  return ScrubPathPatterns(scrubbed);
}

DiagnosticRuntimeInfo CollectDiagnosticRuntimeInfo(SDL_Renderer* sdlRenderer, const std::string& gameTitle,
                                                   const bool isHeadless, const int windowWidth,
                                                   const int windowHeight) {
  DiagnosticRuntimeInfo info{};
#ifdef OCTARINE_ENGINE_VERSION
  info.engineVersion = OCTARINE_ENGINE_VERSION;
#else
  info.engineVersion = "0.4.2";
#endif
  info.gameTitle = gameTitle;
  const char* platform = SDL_GetPlatform();
  info.platform = platform != nullptr ? platform : "Unknown";
  if (sdlRenderer != nullptr) {
    const char* rendererName = SDL_GetRendererName(sdlRenderer);
    info.rendererName = rendererName != nullptr ? rendererName : "";
    info.isGpuRenderer = (info.rendererName == "gpu");
  }
  const char* videoDriver = SDL_GetCurrentVideoDriver();
  info.videoDriver = videoDriver != nullptr ? videoDriver : "";
#ifdef OCTARINE_SHIPPED
  info.isShipped = true;
#else
  info.isShipped = false;
#endif
  info.isHeadless = isHeadless;
  info.windowWidth = windowWidth;
  info.windowHeight = windowHeight;
  info.cpuCores = SDL_GetNumLogicalCPUCores();
  info.systemRamMb = SDL_GetSystemRAM();
  info.residentMemoryBytes = SystemMemory::GetResidentBytes();
  return info;
}

DiagnosticBundleResult BuildDiagnosticBundle(const DiagnosticBundleOptions& options) {
  DiagnosticBundleResult result{};
  if (options.saveDataPath.empty()) {
    result.error = "saveDataPath is empty";
    return result;
  }

  if (options.flushLogger) {
    Logger::Flush();
  }

  const std::filesystem::path saveRoot = Utf8Path(options.saveDataPath);
  const std::filesystem::path diagnosticsDir = saveRoot / "diagnostics";
  std::error_code ec;
  std::filesystem::create_directories(diagnosticsDir, ec);
  if (ec) {
    result.error = "failed to create diagnostics directory: " + ec.message();
    return result;
  }

  const std::filesystem::path bundleFilePath = ChooseUniqueBundlePath(diagnosticsDir);
  const std::string bundlePathUtf8 = PathToUtf8(bundleFilePath);

  ZipWriter zip;
  std::string zipErr;
  if (!zip.Open(bundlePathUtf8, &zipErr)) {
    result.error = zipErr;
    return result;
  }

  AddScrubbedDirectoryEntries(zip, saveRoot / "logs", "logs/", options.maxLogFiles, options.maxFileBytes, false,
                              result.includedEntries);
  AddScrubbedDirectoryEntries(zip, saveRoot / "crashes", "crashes/", options.maxCrashFiles, options.maxFileBytes, true,
                              result.includedEntries);
  AddOptionalBundleArtifacts(zip, saveRoot, options, result.includedEntries);

  if (!zip.Finalize(&zipErr)) {
    std::filesystem::remove(bundleFilePath, ec);
    result.includedEntries.clear();
    result.error = zipErr;
    return result;
  }

  result.ok = true;
  result.bundlePath = bundlePathUtf8;
  return result;
}

}  // namespace octarine
