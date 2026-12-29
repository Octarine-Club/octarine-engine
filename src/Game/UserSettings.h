#pragma once

#include <SDL3/SDL.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__ANDROID__) || defined(SDL_PLATFORM_ANDROID) || defined(SDL_PLATFORM_IOS) || \
    (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)
#ifndef OCTARINE_PLATFORM_MOBILE
#define OCTARINE_PLATFORM_MOBILE 1
#endif
#endif

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "Game/EngineOptions.h"

namespace octarine {

struct WindowRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  bool operator==(const WindowRect&) const = default;
};

struct DisplayBounds {
  std::string name{};
  WindowRect fullBounds{};
  WindowRect usableBounds{};
  float contentScale = 1.0F;
  bool isPrimary = false;
};

struct DisplayModeSpec {
  int width = 0;
  int height = 0;
  float refreshRate = 0.0F;
  bool operator==(const DisplayModeSpec&) const = default;
};

struct FullscreenStatePlan {
  WindowMode mode = WindowMode::Windowed;
  bool fullscreen = false;
  bool useExclusiveMode = false;
  DisplayModeSpec requestedMode{};
  std::optional<DisplayModeSpec> matchedMode{};
};

struct WindowPlacementPlan {
  int displayIndex = -1;
  WindowRect rect{};
  bool maximize = false;
  FullscreenStatePlan fullscreenPlan{};
};

struct CapturedWindowSnapshot {
  bool fullscreen = false;
  bool maximized = false;
  bool resizable = true;
  int displayIndex = -1;
  std::string displayName{};
  std::optional<DisplayModeSpec> exclusiveFullscreenMode{};
  std::optional<WindowRect> normalBounds{};
};

// Persisted user preferences and runtime configuration.
// Stored in the per-user save-data path (<SaveDataPath>/user_settings.ini).
// Automatically records and restores desktop window placement across multi-monitor setups,
// audio volume/mute, engine overrides, and typed game settings defined in C++ or Lua.
struct UserSettings {
  using SettingValue = std::variant<bool, int64_t, double, std::string>;

  static constexpr float kMinUiScale = 0.75F;
  static constexpr float kMaxUiScale = 2.0F;

  // Shipped project defaults seeded from GameConfig on startup so ResetSetting / ResetAllSettings
  // can restore built-in display, audio, and engine settings to the game's authored defaults.
  struct BuiltInDefaults {
    int windowWidth = Constants::kDefaultWindowWidth;
    int windowHeight = Constants::kDefaultWindowHeight;
    WindowMode windowMode = WindowMode::Windowed;
    PresentationMode presentationMode = PresentationMode::Letterbox;
    std::string textureScaleMode = "nearest";
    bool vsync = false;
    bool windowResizable = true;
    float uiScale = 1.0F;
    int fpsTarget = Constants::kFps;
    float masterVolume = 1.0F;
    bool audioMuted = false;
  };

  // Window & Screen Placement (desktop only; no-op on mobile platforms)
  int windowX = -1;
  int windowY = -1;
  int windowWidth = 0;
  int windowHeight = 0;
  int displayIndex = -1;
  std::string displayName{};
  bool fullscreen = false;
  bool maximized = false;
  bool hasWindowPlacement = false;
  std::optional<WindowMode> windowMode{};
  int fullscreenWidth = 0;
  int fullscreenHeight = 0;
  float fullscreenRefreshRate = 0.0F;
  std::optional<PresentationMode> presentationMode{};
  std::optional<std::string> textureScaleMode{};
  std::optional<bool> vsync{};
  std::optional<bool> windowResizable{};
  float uiScale = 1.0F;

  // Audio configuration
  float masterVolume = 1.0F;
  bool audioMuted = false;

  // Engine configuration overrides
  std::optional<int> fpsTarget{};

  // Shipped defaults from config.ini (not serialized to user_settings.ini)
  BuiltInDefaults builtInDefaults{};

  // Typed user/game settings persisted under [settings]
  std::unordered_map<std::string, SettingValue> customSettings{};

  // Registered default values and schema types defined by C++ or Lua
  std::unordered_map<std::string, SettingValue> defaultSettings{};

  // Resolves the effective WindowMode (preferring explicit windowMode, then fullscreen bool, then builtInDefaults).
  [[nodiscard]] WindowMode GetEffectiveWindowMode() const {
    if (windowMode.has_value()) return *windowMode;
    if (fullscreen) return WindowMode::BorderlessFullscreen;
    return builtInDefaults.windowMode;
  }

  // Sets the active WindowMode and synchronizes the legacy `fullscreen` boolean flag.
  void SetWindowMode(WindowMode mode) {
    windowMode = mode;
    fullscreen = (mode != WindowMode::Windowed);
  }

  // Clamps a user UI scale factor into the supported [0.75, 2.0] persistence range.
  [[nodiscard]] static float ClampUiScale(float scale) noexcept;

  // Sets the persisted user UI scale factor (clamped to [0.75, 2.0]).
  void SetUiScale(float scale) noexcept { uiScale = ClampUiScale(scale); }

  // Loads settings from `<saveDataPath>/user_settings.ini`. Returns true if loaded successfully.
  [[nodiscard]] bool Load(const std::string& saveDataPath);

  // Saves settings to `<saveDataPath>/user_settings.ini` atomically. Returns true on success.
  [[nodiscard]] bool Save(const std::string& saveDataPath) const;

  // Captures the live window state (flags, display, position, and dimensions) from an SDL window.
  // No-op on mobile platforms (Android/iOS) or dummy video drivers.
  void CaptureWindow(SDL_Window* window);

  // Restores saved window position, dimensions, display screen, maximized and fullscreen states.
  // No-op on mobile platforms (Android/iOS) or dummy video drivers.
  void ApplyToWindow(SDL_Window* window, int defaultWidth, int defaultHeight) const;

  // Selects the target display index from a plain CPU list of available displays (-1 when empty).
  [[nodiscard]] static int SelectTargetDisplay(const UserSettings& settings,
                                               const std::vector<DisplayBounds>& displays) noexcept;

  // Computes clamped desktop window placement and size from plain display and usable bounds.
  [[nodiscard]] static WindowRect CalculateWindowRect(const UserSettings& settings, const WindowRect& displayBounds,
                                                      const WindowRect& usableBounds, int defaultWidth,
                                                      int defaultHeight) noexcept;

  // Computes the fullscreen transition plan (and optional closest matching display mode).
  [[nodiscard]] static FullscreenStatePlan PlanFullscreenState(
      const UserSettings& settings, int defaultWidth, int defaultHeight,
      const std::vector<DisplayModeSpec>& availableModes = {}) noexcept;

  // Plans full window restoration (target display, fullscreen transition, and clamped window rect).
  [[nodiscard]] static WindowPlacementPlan PlanWindowApplication(
      const UserSettings& settings, const std::vector<DisplayBounds>& displays, int defaultWidth, int defaultHeight,
      const std::vector<DisplayModeSpec>& targetDisplayModes = {}) noexcept;

  // Applies a captured desktop window state snapshot to this settings instance.
  void ApplyCapturedWindowSnapshot(const CapturedWindowSnapshot& snapshot);

  // Defines a setting key with its default value and expected type.
  // If a value for `key` was already loaded from disk, coerces it to match `defaultValue`'s type
  // or resets it to `defaultValue` if incompatible.
  void DefineSetting(const std::string& key, SettingValue defaultValue);

  // Sets a typed setting value. If `key` was defined with a default, validates type compatibility.
  bool SetSetting(const std::string& key, SettingValue value);

  // Gets the current typed setting value (persisted override if present, otherwise defined default).
  [[nodiscard]] std::optional<SettingValue> GetSetting(const std::string& key) const;

  // Gets the registered default value for `key`, if defined.
  [[nodiscard]] std::optional<SettingValue> GetDefaultSetting(const std::string& key) const;

  // Checks whether a setting key is defined or has a custom value.
  [[nodiscard]] bool HasSetting(const std::string& key) const;

  // Resets a setting key to its defined default (or removes it if no default was defined).
  bool ResetSetting(const std::string& key);

  // Resets all custom settings back to their defined defaults.
  void ResetAllSettings();

  // Gets a custom setting formatted as a string, returning defaultValue if not found.
  [[nodiscard]] std::string GetCustomSetting(const std::string& key, const std::string& defaultValue = "") const;

  // Sets a custom string setting.
  void SetCustomSetting(const std::string& key, const std::string& value);

  // Checks whether a setting key exists.
  [[nodiscard]] bool HasCustomSetting(const std::string& key) const;

  // Parses INI formatted text into a UserSettings struct.
  static UserSettings Parse(std::string_view text);

  // Serializes UserSettings into an INI formatted string.
  [[nodiscard]] std::string Serialize() const;
};

}  // namespace octarine
