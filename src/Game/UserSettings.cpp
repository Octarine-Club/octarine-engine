#include "Game/UserSettings.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "General/FileSandbox.h"
#include "General/IniParser.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"

namespace octarine {

namespace {

void ApplyFullscreenResAndPresentationKeys(UserSettings& s, const std::string& key, const std::string& val) {
  if (key == "fullscreen_width" || key == "fullscreenWidth") {
    s.fullscreenWidth = std::max(0, std::stoi(val));
  } else if (key == "fullscreen_height" || key == "fullscreenHeight") {
    s.fullscreenHeight = std::max(0, std::stoi(val));
  } else if (key == "fullscreen_refresh_rate" || key == "fullscreenRefreshRate" || key == "refresh_rate") {
    const float hz = std::stof(val);
    if (std::isfinite(hz)) {
      s.fullscreenRefreshRate = std::max(0.0F, hz);
    }
  } else if (key == "vsync") {
    s.vsync = IniParser::ParseBool(val);
  } else if (key == "resizable" || key == "window_resizable" || key == "windowResizable") {
    s.windowResizable = IniParser::ParseBool(val);
  } else if (key == "ui_scale" || key == "uiScale" || key == "UiScale") {
    s.uiScale = UserSettings::ClampUiScale(std::stof(val));
  }
}

void ApplyWindowModeAndDisplayKeys(UserSettings& s, const std::string& key, const std::string& val) {
  if (key == "mode" || key == "window_mode" || key == "windowMode") {
    if (const auto parsed = ParseWindowMode(val)) {
      s.SetWindowMode(*parsed);
    }
    return;
  }
  if (key == "presentation_mode" || key == "presentationMode") {
    if (const auto parsed = ParsePresentationMode(val)) {
      s.presentationMode = *parsed;
    }
    return;
  }
  if (key == "texture_scale_mode" || key == "textureScaleMode" || key == "scale_mode" || key == "scaling_mode") {
    if (const auto parsed = ParseScaleModeString(val)) {
      s.textureScaleMode = toScaleModeString(*parsed);
    }
    return;
  }
  ApplyFullscreenResAndPresentationKeys(s, key, val);
}

void ApplyWindowPlacementKeys(UserSettings& s, const std::string& key, const std::string& val, bool& handled) {
  handled = true;
  if (key == "x") {
    s.windowX = std::stoi(val);
    s.hasWindowPlacement = true;
  } else if (key == "y") {
    s.windowY = std::stoi(val);
    s.hasWindowPlacement = true;
  } else if (key == "width") {
    s.windowWidth = std::stoi(val);
  } else if (key == "height") {
    s.windowHeight = std::stoi(val);
  } else if (key == "display_index" || key == "displayIndex") {
    s.displayIndex = std::stoi(val);
  } else if (key == "display_name" || key == "displayName") {
    s.displayName = val;
  } else {
    handled = false;
  }
}

void ApplyWindowKey(UserSettings& s, const std::string& key, const std::string& val) {
  bool handled = false;
  ApplyWindowPlacementKeys(s, key, val, handled);
  if (handled) return;

  if (key == "fullscreen") {
    s.fullscreen = IniParser::ParseBool(val);
    if (!s.windowMode.has_value()) {
      s.windowMode = s.fullscreen ? WindowMode::BorderlessFullscreen : WindowMode::Windowed;
    }
    return;
  }
  if (key == "maximized") {
    s.maximized = IniParser::ParseBool(val);
    return;
  }
  ApplyWindowModeAndDisplayKeys(s, key, val);
}

void ApplyAudioKey(UserSettings& s, const std::string& key, const std::string& val) {
  if (key == "master_volume" || key == "masterVolume") {
    const float vol = std::stof(val);
    if (std::isfinite(vol)) {
      s.masterVolume = std::clamp(vol, 0.0F, 1.0F);
    }
    return;
  }
  if (key == "muted" || key == "audio_muted" || key == "audioMuted") {
    s.audioMuted = IniParser::ParseBool(val);
    return;
  }
}

void ApplyEngineKey(UserSettings& s, const std::string& key, const std::string& val) {
  if (key == "fps_target" || key == "fpsTarget") {
    s.fpsTarget = std::max(0, std::stoi(val));
    return;
  }
  if (key == "vsync") {
    s.vsync = IniParser::ParseBool(val);
    return;
  }
  if (key == "presentation_mode" || key == "presentationMode") {
    if (const auto parsed = ParsePresentationMode(val)) {
      s.presentationMode = *parsed;
    }
    return;
  }
  if (key == "texture_scale_mode" || key == "textureScaleMode" || key == "scale_mode" || key == "scaling_mode") {
    if (const auto parsed = ParseScaleModeString(val)) {
      s.textureScaleMode = toScaleModeString(*parsed);
    }
    return;
  }
}

void ApplyPrefixedOrCustomKey(UserSettings& settings, const std::string& key, const std::string& val) {
  if (key.starts_with("window.")) {
    ApplyWindowKey(settings, key.substr(7), val);
  } else if (key.starts_with("display.")) {
    ApplyWindowKey(settings, key.substr(8), val);
  } else if (key.starts_with("audio.")) {
    ApplyAudioKey(settings, key.substr(6), val);
  } else if (key.starts_with("engine.")) {
    ApplyEngineKey(settings, key.substr(7), val);
  } else {
    settings.customSettings[key] = IniParser::ParseValue(val);
  }
}

void DispatchSetting(UserSettings& settings, std::string_view section, const std::string& key, const std::string& val) {
  if (section == "window" || section == "display" || section == "Display") {
    ApplyWindowKey(settings, key, val);
  } else if (section == "audio") {
    ApplyAudioKey(settings, key, val);
  } else if (section == "engine") {
    ApplyEngineKey(settings, key, val);
  } else if (section == "settings" || section == "custom") {
    settings.customSettings[key] = IniParser::ParseValue(val);
  } else {
    ApplyPrefixedOrCustomKey(settings, key, val);
  }
}

int ClampInt64ToInt(const int64_t value) noexcept {
  return static_cast<int>(std::clamp<int64_t>(value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

float SanitizeRefreshRate(const float hz) noexcept { return (std::isfinite(hz) && hz > 0.0F) ? hz : 0.0F; }

bool PointInRectSafe(const int px, const int py, const WindowRect& rect) noexcept {
  if (rect.w <= 0 || rect.h <= 0) {
    return false;
  }
  const int64_t x = px;
  const int64_t y = py;
  const int64_t left = rect.x;
  const int64_t top = rect.y;
  const int64_t right = left + static_cast<int64_t>(rect.w);
  const int64_t bottom = top + static_cast<int64_t>(rect.h);
  return x >= left && x < right && y >= top && y < bottom;
}

std::optional<DisplayModeSpec> FindClosestDisplayMode(const DisplayModeSpec& requested,
                                                      const std::vector<DisplayModeSpec>& availableModes) noexcept {
  const float reqHz = SanitizeRefreshRate(requested.refreshRate);
  const DisplayModeSpec* best = nullptr;
  double bestScore = std::numeric_limits<double>::infinity();
  for (const auto& candidate : availableModes) {
    if (candidate.width <= 0 || candidate.height <= 0) {
      continue;
    }
    const double dw = static_cast<double>(candidate.width) - static_cast<double>(requested.width);
    const double dh = static_cast<double>(candidate.height) - static_cast<double>(requested.height);
    const float candHz = SanitizeRefreshRate(candidate.refreshRate);
    const double dHz =
        (reqHz > 0.0F && candHz > 0.0F) ? std::abs(static_cast<double>(reqHz) - static_cast<double>(candHz)) : 0.0;
    const double score = dw * dw + dh * dh + dHz * 100.0;
    if (score < bestScore) {
      bestScore = score;
      best = &candidate;
    }
  }
  return (best != nullptr) ? std::optional<DisplayModeSpec>{*best} : std::nullopt;
}

#ifndef OCTARINE_PLATFORM_MOBILE
WindowRect ToWindowRect(const SDL_Rect& r) noexcept { return {r.x, r.y, r.w, r.h}; }

DisplayBounds QuerySingleDisplayBounds(SDL_DisplayID dispId, SDL_DisplayID primaryId) {
  DisplayBounds info;
  const char* name = SDL_GetDisplayName(dispId);
  info.name = (name != nullptr) ? name : "";
  SDL_Rect fullRect{0, 0, 0, 0};
  SDL_GetDisplayBounds(dispId, &fullRect);
  info.fullBounds = ToWindowRect(fullRect);

  SDL_Rect usableRect{0, 0, 0, 0};
  if (SDL_GetDisplayUsableBounds(dispId, &usableRect)) {
    info.usableBounds = ToWindowRect(usableRect);
  } else {
    info.usableBounds = info.fullBounds;
  }
  const float scale = SDL_GetDisplayContentScale(dispId);
  info.contentScale = (std::isfinite(scale) && scale > 0.0F) ? scale : 1.0F;
  info.isPrimary = (dispId == primaryId);
  return info;
}

std::pair<std::vector<SDL_DisplayID>, std::vector<DisplayBounds>> GatherLiveDisplays() {
  std::vector<SDL_DisplayID> ids;
  std::vector<DisplayBounds> infos;
  const SDL_DisplayID primary = SDL_GetPrimaryDisplay();

  int count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&count);
  if (displays != nullptr && count > 0) {
    ids.reserve(static_cast<size_t>(count));
    infos.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
      ids.push_back(displays[i]);
      infos.push_back(QuerySingleDisplayBounds(displays[i], primary));
    }
  } else if (primary != 0) {
    ids.push_back(primary);
    infos.push_back(QuerySingleDisplayBounds(primary, primary));
  }
  if (displays != nullptr) {
    SDL_free(displays);
  }
  return {std::move(ids), std::move(infos)};
}

void CaptureDisplayInfo(SDL_Window* window, int& displayIndex, std::string& displayName) {
  const SDL_DisplayID dispID = SDL_GetDisplayForWindow(window);
  if (dispID == 0) return;

  const char* name = SDL_GetDisplayName(dispID);
  displayName = (name != nullptr) ? name : "";

  int count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&count);
  if (displays == nullptr) return;

  for (int i = 0; i < count; ++i) {
    if (displays[i] == dispID) {
      displayIndex = i;
      break;
    }
  }
  SDL_free(displays);
}

std::optional<WindowRect> CaptureNormalWindowBounds(SDL_Window* window) {
  int curX = 0;
  int curY = 0;
  int curW = 0;
  int curH = 0;
  if (!SDL_GetWindowPosition(window, &curX, &curY) || !SDL_GetWindowSize(window, &curW, &curH)) {
    return std::nullopt;
  }
  if (curW > 0 && curH > 0) {
    return WindowRect{curX, curY, curW, curH};
  }
  return std::nullopt;
}

void ApplyFullscreenState(SDL_Window* window, SDL_DisplayID targetDisplay, const FullscreenStatePlan& plan) {
  if (plan.useExclusiveMode) {
    SDL_DisplayMode closest{};
    if (SDL_GetClosestFullscreenDisplayMode(targetDisplay, plan.requestedMode.width, plan.requestedMode.height,
                                            plan.requestedMode.refreshRate, true, &closest)) {
      SDL_SetWindowFullscreenMode(window, &closest);
    }
    SDL_SetWindowFullscreen(window, true);
    SDL_SyncWindow(window);
    return;
  }
  if (plan.fullscreen) {
    SDL_SetWindowFullscreenMode(window, nullptr);
    SDL_SetWindowFullscreen(window, true);
    SDL_SyncWindow(window);
    return;
  }
  SDL_SetWindowFullscreen(window, false);
  SDL_SyncWindow(window);
}
#endif

std::string GetSettingsFilePath(const std::string& saveDataPath) {
  if (saveDataPath.empty()) return {};
  if (saveDataPath.back() == '/' || saveDataPath.back() == '\\') {
    return saveDataPath + "user_settings.ini";
  }
  return saveDataPath + "/user_settings.ini";
}

bool MatchesAnyKey(std::string_view key, std::initializer_list<std::string_view> candidates) {
  return std::any_of(candidates.begin(), candidates.end(), [key](std::string_view c) { return key == c; });
}

bool ResetBuiltInFullscreenAndPresentationKey(UserSettings& s, const std::string& key) {
  if (MatchesAnyKey(key, {"fullscreen_width", "window.fullscreen_width"})) {
    s.fullscreenWidth = 0;
    return true;
  }
  if (MatchesAnyKey(key, {"fullscreen_height", "window.fullscreen_height"})) {
    s.fullscreenHeight = 0;
    return true;
  }
  if (MatchesAnyKey(key, {"fullscreen_refresh_rate", "window.fullscreen_refresh_rate"})) {
    s.fullscreenRefreshRate = 0.0F;
    return true;
  }
  if (MatchesAnyKey(key, {"presentation_mode", "window.presentation_mode", "engine.presentation_mode"})) {
    s.presentationMode = s.builtInDefaults.presentationMode;
    return true;
  }
  if (MatchesAnyKey(key,
                    {"texture_scale_mode", "window.texture_scale_mode", "engine.texture_scale_mode", "scale_mode"})) {
    s.textureScaleMode = s.builtInDefaults.textureScaleMode;
    return true;
  }
  if (MatchesAnyKey(key, {"vsync", "window.vsync", "engine.vsync"})) {
    s.vsync = s.builtInDefaults.vsync;
    return true;
  }
  if (MatchesAnyKey(key, {"window_resizable", "window.resizable", "resizable"})) {
    s.windowResizable = s.builtInDefaults.windowResizable;
    return true;
  }
  if (MatchesAnyKey(key, {"ui_scale", "window.ui_scale", "display.ui_scale"})) {
    s.uiScale = UserSettings::ClampUiScale(s.builtInDefaults.uiScale);
    return true;
  }
  return false;
}

bool ResetBuiltInWindowKey(UserSettings& s, const std::string& key) {
  if (key == "fullscreen" || key == "window.fullscreen" || key == "window_mode" || key == "window.mode" ||
      key == "mode") {
    s.SetWindowMode(s.builtInDefaults.windowMode);
    return true;
  }
  if (key == "maximized" || key == "window.maximized") {
    s.maximized = false;
    return true;
  }
  if (key == "window_width" || key == "window.width") {
    s.windowWidth = s.builtInDefaults.windowWidth;
    return true;
  }
  if (key == "window_height" || key == "window.height") {
    s.windowHeight = s.builtInDefaults.windowHeight;
    return true;
  }
  return ResetBuiltInFullscreenAndPresentationKey(s, key);
}

bool ResetBuiltInAudioOrEngineKey(UserSettings& s, const std::string& key) {
  if (key == "master_volume" || key == "audio.master_volume") {
    s.masterVolume = s.builtInDefaults.masterVolume;
    return true;
  }
  if (key == "audio_muted" || key == "audio.muted" || key == "audio.audio_muted" || key == "muted") {
    s.audioMuted = s.builtInDefaults.audioMuted;
    return true;
  }
  if (key == "fps_target" || key == "engine.fps_target") {
    s.fpsTarget = s.builtInDefaults.fpsTarget;
    return true;
  }
  return false;
}

int FindDisplayIndexByName(const std::vector<DisplayBounds>& displays, const std::string& name) noexcept {
  if (name.empty()) return -1;
  for (size_t i = 0; i < displays.size(); ++i) {
    if (displays[i].name == name) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int FindDisplayIndexForPoint(const std::vector<DisplayBounds>& displays, const int x, const int y) noexcept {
  for (size_t i = 0; i < displays.size(); ++i) {
    if (PointInRectSafe(x, y, displays[i].fullBounds)) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int FindPrimaryDisplayIndex(const std::vector<DisplayBounds>& displays) noexcept {
  for (size_t i = 0; i < displays.size(); ++i) {
    if (displays[i].isPrimary) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

bool IsPointWithinDisplayMargin(const int winX, const int winY, const WindowRect& display) noexcept {
  const int64_t dispX = display.x;
  const int64_t dispY = display.y;
  const int64_t dispRight = dispX + static_cast<int64_t>(display.w);
  const int64_t dispBottom = dispY + static_cast<int64_t>(display.h);
  const int64_t x = winX;
  const int64_t y = winY;
  return x >= dispX - 100 && x < dispRight && y >= dispY - 100 && y < dispBottom;
}

int ResolvePositiveDim(const int primary, const int secondary, const int fallback) noexcept {
  if (primary > 0) return primary;
  if (secondary > 0) return secondary;
  return fallback;
}

std::pair<int64_t, int64_t> ResolveWindowOrigin(const UserSettings& settings, const WindowRect& display,
                                                const WindowRect& usable, const int64_t w, const int64_t h) noexcept {
  const int64_t usableX = usable.x;
  const int64_t usableY = usable.y;
  const int64_t usableW = usable.w;
  const int64_t usableH = usable.h;
  if (settings.hasWindowPlacement && IsPointWithinDisplayMargin(settings.windowX, settings.windowY, display)) {
    const int64_t maxX = usableX + std::max<int64_t>(0, usableW - 100);
    const int64_t maxY = usableY + std::max<int64_t>(0, usableH - 50);
    return {std::clamp<int64_t>(settings.windowX, usableX, maxX), std::clamp<int64_t>(settings.windowY, usableY, maxY)};
  }
  return {usableX + (usableW - w) / 2, usableY + (usableH - h) / 2};
}

}  // namespace

float UserSettings::ClampUiScale(const float scale) noexcept {
  if (!std::isfinite(scale)) return 1.0F;
  return std::clamp(scale, kMinUiScale, kMaxUiScale);
}

bool UserSettings::Load(const std::string& saveDataPath) {
  if (saveDataPath.empty()) return false;
  const std::string fullPath = GetSettingsFilePath(saveDataPath);
  std::ifstream file(Utf8Path(fullPath));
  if (!file.is_open()) return false;

  std::ostringstream ss;
  ss << file.rdbuf();
  auto existingDefaults = std::move(defaultSettings);
  const auto existingBuiltIn = builtInDefaults;
  *this = Parse(ss.str());
  builtInDefaults = existingBuiltIn;
  for (auto& [key, defVal] : existingDefaults) {
    DefineSetting(key, std::move(defVal));
  }
  Logger::Info("Loaded user settings from " + fullPath);
  return true;
}

bool UserSettings::Save(const std::string& saveDataPath) const {
  if (saveDataPath.empty()) return false;
  const std::string fullPath = GetSettingsFilePath(saveDataPath);
  const bool ok = file_sandbox::WriteFileAtomic(fullPath, Serialize());
  if (ok) {
    Logger::Info("Saved user settings to " + fullPath);
  } else {
    Logger::Error("Failed to save user settings to " + fullPath);
  }
  return ok;
}

int UserSettings::SelectTargetDisplay(const UserSettings& settings,
                                      const std::vector<DisplayBounds>& displays) noexcept {
  if (displays.empty()) {
    return -1;
  }
  if (const int byName = FindDisplayIndexByName(displays, settings.displayName); byName >= 0) {
    return byName;
  }
  const int count = static_cast<int>(displays.size());
  if (settings.displayIndex >= 0 && settings.displayIndex < count) {
    return settings.displayIndex;
  }
  if (settings.hasWindowPlacement) {
    if (const int byPoint = FindDisplayIndexForPoint(displays, settings.windowX, settings.windowY); byPoint >= 0) {
      return byPoint;
    }
  }
  return FindPrimaryDisplayIndex(displays);
}

WindowRect UserSettings::CalculateWindowRect(const UserSettings& settings, const WindowRect& displayBounds,
                                             const WindowRect& usableBounds, int defaultWidth,
                                             int defaultHeight) noexcept {
  const WindowRect effectiveUsable = (usableBounds.w > 0 && usableBounds.h > 0) ? usableBounds : displayBounds;
  int64_t w = ResolvePositiveDim(settings.windowWidth, defaultWidth, Constants::kDefaultWindowWidth);
  int64_t h = ResolvePositiveDim(settings.windowHeight, defaultHeight, Constants::kDefaultWindowHeight);

  if (effectiveUsable.w <= 0 || effectiveUsable.h <= 0) {
    return {0, 0, ClampInt64ToInt(w), ClampInt64ToInt(h)};
  }

  w = std::min<int64_t>(w, effectiveUsable.w);
  h = std::min<int64_t>(h, effectiveUsable.h);
  const WindowRect effectiveDisplay = (displayBounds.w > 0 && displayBounds.h > 0) ? displayBounds : effectiveUsable;
  const auto [x, y] = ResolveWindowOrigin(settings, effectiveDisplay, effectiveUsable, w, h);
  return {ClampInt64ToInt(x), ClampInt64ToInt(y), ClampInt64ToInt(w), ClampInt64ToInt(h)};
}

FullscreenStatePlan UserSettings::PlanFullscreenState(const UserSettings& settings, int defaultWidth, int defaultHeight,
                                                      const std::vector<DisplayModeSpec>& availableModes) noexcept {
  FullscreenStatePlan plan;
  plan.mode = settings.GetEffectiveWindowMode();
  if (plan.mode == WindowMode::ExclusiveFullscreen) {
    const int safeDefaultW = ResolvePositiveDim(defaultWidth, Constants::kDefaultWindowWidth, 1280);
    const int safeDefaultH = ResolvePositiveDim(defaultHeight, Constants::kDefaultWindowHeight, 720);
    plan.fullscreen = true;
    plan.useExclusiveMode = true;
    plan.requestedMode.width = ResolvePositiveDim(settings.fullscreenWidth, settings.windowWidth, safeDefaultW);
    plan.requestedMode.height = ResolvePositiveDim(settings.fullscreenHeight, settings.windowHeight, safeDefaultH);
    plan.requestedMode.refreshRate = SanitizeRefreshRate(settings.fullscreenRefreshRate);
    if (!availableModes.empty()) {
      plan.matchedMode = FindClosestDisplayMode(plan.requestedMode, availableModes);
    }
    return plan;
  }
  plan.fullscreen = (plan.mode == WindowMode::BorderlessFullscreen);
  plan.useExclusiveMode = false;
  return plan;
}

WindowPlacementPlan UserSettings::PlanWindowApplication(
    const UserSettings& settings, const std::vector<DisplayBounds>& displays, int defaultWidth, int defaultHeight,
    const std::vector<DisplayModeSpec>& targetDisplayModes) noexcept {
  WindowPlacementPlan plan;
  plan.displayIndex = SelectTargetDisplay(settings, displays);
  plan.fullscreenPlan = PlanFullscreenState(settings, defaultWidth, defaultHeight, targetDisplayModes);
  if (plan.displayIndex < 0 || static_cast<size_t>(plan.displayIndex) >= displays.size()) {
    return plan;
  }
  if (plan.fullscreenPlan.mode == WindowMode::Windowed) {
    const auto& disp = displays[static_cast<size_t>(plan.displayIndex)];
    plan.rect = CalculateWindowRect(settings, disp.fullBounds, disp.usableBounds, defaultWidth, defaultHeight);
    plan.maximize = settings.maximized;
  }
  return plan;
}

void UserSettings::ApplyCapturedWindowSnapshot(const CapturedWindowSnapshot& snapshot) {
  fullscreen = snapshot.fullscreen;
  maximized = snapshot.maximized;
  windowResizable = snapshot.resizable;
  fullscreenRefreshRate = SanitizeRefreshRate(fullscreenRefreshRate);

  if (!fullscreen) {
    windowMode = WindowMode::Windowed;
  } else if (snapshot.exclusiveFullscreenMode.has_value()) {
    windowMode = WindowMode::ExclusiveFullscreen;
    if (snapshot.exclusiveFullscreenMode->width > 0 && snapshot.exclusiveFullscreenMode->height > 0) {
      fullscreenWidth = snapshot.exclusiveFullscreenMode->width;
      fullscreenHeight = snapshot.exclusiveFullscreenMode->height;
    }
    const float capturedHz = SanitizeRefreshRate(snapshot.exclusiveFullscreenMode->refreshRate);
    if (capturedHz > 0.0F) {
      fullscreenRefreshRate = capturedHz;
    }
  } else if (!windowMode.has_value() || *windowMode == WindowMode::Windowed) {
    windowMode = WindowMode::BorderlessFullscreen;
  }

  if (snapshot.displayIndex >= 0 || !snapshot.displayName.empty()) {
    displayIndex = snapshot.displayIndex;
    displayName = snapshot.displayName;
  }

  if (!fullscreen && !maximized && snapshot.normalBounds.has_value() && snapshot.normalBounds->w > 0 &&
      snapshot.normalBounds->h > 0) {
    windowX = snapshot.normalBounds->x;
    windowY = snapshot.normalBounds->y;
    windowWidth = snapshot.normalBounds->w;
    windowHeight = snapshot.normalBounds->h;
    hasWindowPlacement = true;
  }
}

void UserSettings::CaptureWindow([[maybe_unused]] SDL_Window* window) {
#ifdef OCTARINE_PLATFORM_MOBILE
  // Mobile OSes manage a single fullscreen surface; desktop window placement does not apply.
  return;
#else
  if (window == nullptr) return;

  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver != nullptr && std::string_view(driver) == "dummy") {
    return;
  }

  CapturedWindowSnapshot snapshot;
  const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
  snapshot.fullscreen = (flags & SDL_WINDOW_FULLSCREEN) != 0;
  snapshot.maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
  snapshot.resizable = (flags & SDL_WINDOW_RESIZABLE) != 0;

  if (snapshot.fullscreen) {
    if (const SDL_DisplayMode* fsMode = SDL_GetWindowFullscreenMode(window)) {
      snapshot.exclusiveFullscreenMode = DisplayModeSpec{fsMode->w, fsMode->h, fsMode->refresh_rate};
    }
  }

  snapshot.displayIndex = displayIndex;
  snapshot.displayName = displayName;
  CaptureDisplayInfo(window, snapshot.displayIndex, snapshot.displayName);

  if (!snapshot.fullscreen && !snapshot.maximized) {
    snapshot.normalBounds = CaptureNormalWindowBounds(window);
  }

  ApplyCapturedWindowSnapshot(snapshot);
#endif
}

void UserSettings::ApplyToWindow([[maybe_unused]] SDL_Window* window, [[maybe_unused]] int defaultWidth,
                                 [[maybe_unused]] int defaultHeight) const {
#ifdef OCTARINE_PLATFORM_MOBILE
  return;
#else
  if (window == nullptr) return;

  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver != nullptr && std::string_view(driver) == "dummy") {
    return;
  }

  if (windowResizable.has_value()) {
    SDL_SetWindowResizable(window, *windowResizable);
  }

  const auto [displayIds, displayInfos] = GatherLiveDisplays();
  const WindowPlacementPlan plan = PlanWindowApplication(*this, displayInfos, defaultWidth, defaultHeight);
  if (plan.displayIndex < 0 || static_cast<size_t>(plan.displayIndex) >= displayIds.size()) {
    return;
  }

  const SDL_DisplayID targetDisplay = displayIds[static_cast<size_t>(plan.displayIndex)];
  if (targetDisplay == 0) return;

  if (plan.fullscreenPlan.mode == WindowMode::Windowed) {
    ApplyFullscreenState(window, targetDisplay, plan.fullscreenPlan);
    SDL_SetWindowSize(window, plan.rect.w, plan.rect.h);
    SDL_SetWindowPosition(window, plan.rect.x, plan.rect.y);
    if (plan.maximize) {
      SDL_MaximizeWindow(window);
    }
    SDL_SyncWindow(window);
  } else {
    ApplyFullscreenState(window, targetDisplay, plan.fullscreenPlan);
  }
#endif
}

void UserSettings::DefineSetting(const std::string& key, SettingValue defaultValue) {
  if (key.empty()) return;
  if (const auto it = customSettings.find(key); it != customSettings.end()) {
    if (const auto coerced = IniParser::CoerceValue(it->second, defaultValue)) {
      it->second = *coerced;
    } else {
      Logger::Warn("UserSettings::DefineSetting: saved value for '" + key +
                   "' had incompatible type; resetting to default.");
      it->second = defaultValue;
    }
  }
  defaultSettings[key] = std::move(defaultValue);
}

bool UserSettings::SetSetting(const std::string& key, SettingValue value) {
  if (key.empty()) return false;
  if (const auto defIt = defaultSettings.find(key); defIt != defaultSettings.end()) {
    const auto coerced = IniParser::CoerceValue(value, defIt->second);
    if (!coerced.has_value()) {
      Logger::Warn("UserSettings::SetSetting: type mismatch for defined setting '" + key + "'");
      return false;
    }
    customSettings[key] = *coerced;
    return true;
  }
  customSettings[key] = std::move(value);
  return true;
}

std::optional<UserSettings::SettingValue> UserSettings::GetSetting(const std::string& key) const {
  if (const auto it = customSettings.find(key); it != customSettings.end()) {
    return it->second;
  }
  if (const auto defIt = defaultSettings.find(key); defIt != defaultSettings.end()) {
    return defIt->second;
  }
  return std::nullopt;
}

std::optional<UserSettings::SettingValue> UserSettings::GetDefaultSetting(const std::string& key) const {
  if (const auto defIt = defaultSettings.find(key); defIt != defaultSettings.end()) {
    return defIt->second;
  }
  return std::nullopt;
}

bool UserSettings::HasSetting(const std::string& key) const {
  return customSettings.contains(key) || defaultSettings.contains(key);
}

bool UserSettings::ResetSetting(const std::string& key) {
  if (ResetBuiltInWindowKey(*this, key) || ResetBuiltInAudioOrEngineKey(*this, key)) {
    return true;
  }
  if (const auto defIt = defaultSettings.find(key); defIt != defaultSettings.end()) {
    customSettings[key] = defIt->second;
    return true;
  }
  return customSettings.erase(key) > 0;
}

void UserSettings::ResetAllSettings() {
  SetWindowMode(builtInDefaults.windowMode);
  maximized = false;
  windowWidth = builtInDefaults.windowWidth;
  windowHeight = builtInDefaults.windowHeight;
  fullscreenWidth = 0;
  fullscreenHeight = 0;
  fullscreenRefreshRate = 0.0F;
  presentationMode = builtInDefaults.presentationMode;
  textureScaleMode = builtInDefaults.textureScaleMode;
  vsync = builtInDefaults.vsync;
  windowResizable = builtInDefaults.windowResizable;
  uiScale = ClampUiScale(builtInDefaults.uiScale);
  masterVolume = builtInDefaults.masterVolume;
  audioMuted = builtInDefaults.audioMuted;
  fpsTarget = builtInDefaults.fpsTarget;

  customSettings.clear();
  for (const auto& [key, defVal] : defaultSettings) {
    customSettings[key] = defVal;
  }
}

std::string UserSettings::GetCustomSetting(const std::string& key, const std::string& defaultValue) const {
  const auto val = GetSetting(key);
  return val.has_value() ? IniParser::ValueToPlainString(*val) : defaultValue;
}

void UserSettings::SetCustomSetting(const std::string& key, const std::string& value) {
  static_cast<void>(SetSetting(key, SettingValue{value}));
}

bool UserSettings::HasCustomSetting(const std::string& key) const { return HasSetting(key); }

UserSettings UserSettings::Parse(std::string_view text) {
  UserSettings settings;
  for (const auto& entry : IniParser::ParseEntries(text)) {
    try {
      DispatchSetting(settings, entry.section, entry.key, entry.value);
    } catch (const std::exception& e) {
      Logger::Warn("UserSettings::Parse: error parsing key '" + entry.key + "': " + e.what());
    }
  }
  return settings;
}

namespace {
void SerializeWindowDisplayOptions(std::ostringstream& ss, const UserSettings& s) {
  if (s.windowMode.has_value()) {
    ss << "mode = " << WindowModeToString(*s.windowMode) << "\n";
  }
  ss << "fullscreen = " << (s.fullscreen ? "true" : "false") << "\n";
  ss << "maximized = " << (s.maximized ? "true" : "false") << "\n";
  if (s.fullscreenWidth > 0 && s.fullscreenHeight > 0) {
    ss << "fullscreen_width = " << s.fullscreenWidth << "\n";
    ss << "fullscreen_height = " << s.fullscreenHeight << "\n";
  }
  if (s.fullscreenRefreshRate > 0.0F) {
    ss << "fullscreen_refresh_rate = " << s.fullscreenRefreshRate << "\n";
  }
  if (s.presentationMode.has_value()) {
    ss << "presentation_mode = " << PresentationModeToString(*s.presentationMode) << "\n";
  }
  if (s.textureScaleMode.has_value() && !s.textureScaleMode->empty()) {
    ss << "texture_scale_mode = " << *s.textureScaleMode << "\n";
  }
  if (s.vsync.has_value()) {
    ss << "vsync = " << (*s.vsync ? "true" : "false") << "\n";
  }
  if (s.windowResizable.has_value()) {
    ss << "resizable = " << (*s.windowResizable ? "true" : "false") << "\n";
  }
  ss << "ui_scale = " << UserSettings::ClampUiScale(s.uiScale) << "\n";
}

void SerializeWindowSection(std::ostringstream& ss, const UserSettings& s) {
  ss << "[window]\n";
  if (s.hasWindowPlacement) {
    ss << "x = " << s.windowX << "\n";
    ss << "y = " << s.windowY << "\n";
  }
  if (s.windowWidth > 0 && s.windowHeight > 0) {
    ss << "width = " << s.windowWidth << "\n";
    ss << "height = " << s.windowHeight << "\n";
  }
  if (s.displayIndex >= 0) {
    ss << "display_index = " << s.displayIndex << "\n";
  }
  if (!s.displayName.empty()) {
    ss << "display_name = " << s.displayName << "\n";
  }
  SerializeWindowDisplayOptions(ss, s);
}

void SerializeEngineSection(std::ostringstream& ss, const UserSettings& s) {
  if (!s.fpsTarget.has_value()) {
    return;
  }
  ss << "\n[engine]\n";
  if (s.fpsTarget.has_value()) {
    ss << "fps_target = " << *s.fpsTarget << "\n";
  }
}
}  // namespace

std::string UserSettings::Serialize() const {
  std::ostringstream ss;
  ss << "# Octarine User Settings\n\n";

  SerializeWindowSection(ss, *this);

  ss << "\n[audio]\n";
  ss << "master_volume = " << masterVolume << "\n";
  ss << "muted = " << (audioMuted ? "true" : "false") << "\n";

  SerializeEngineSection(ss, *this);

  std::set<std::string> allKeys;
  for (const auto& [k, _] : defaultSettings) allKeys.insert(k);
  for (const auto& [k, _] : customSettings) allKeys.insert(k);

  if (!allKeys.empty()) {
    ss << "\n[settings]\n";
    for (const auto& k : allKeys) {
      if (const auto val = GetSetting(k)) {
        ss << k << " = " << IniParser::FormatValue(*val) << "\n";
      }
    }
  }

  return ss.str();
}

}  // namespace octarine
