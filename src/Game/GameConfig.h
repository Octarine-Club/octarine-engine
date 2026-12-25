#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "Game/EngineOptions.h"
#include "General/Constants.h"
#include "General/Logger.h"

class GameConfig {
 public:
  static constexpr const char* kConfigFileName = "config.ini";

  GameConfig() = default;
  ~GameConfig() = default;

  GameConfig(const GameConfig&) = default;
  GameConfig& operator=(const GameConfig&) = default;

  GameConfig(GameConfig&&) = default;
  GameConfig& operator=(GameConfig&&) = default;

  bool LoadConfig(const std::unordered_map<std::string, std::string>& settings);

  bool LoadConfigFromFile(const std::string& assetPath);
  bool LoadConfigFromStream(struct SDL_IOStream* io, const std::string& assetPath);

  [[nodiscard]] bool HasLoadedConfig() const { return has_loaded_config_; }
  [[nodiscard]] bool HasExplicitBaseResolution() const noexcept { return base_width_ > 0 && base_height_ > 0; }

  [[nodiscard]] const EngineOptions& GetEngineOptions() const;
  [[nodiscard]] EngineOptions& GetEngineOptions();

  [[nodiscard]] std::string GetAssetPath() const;
  [[nodiscard]] std::string GetGameTitle() const;
  [[nodiscard]] std::string GetStartupScript() const;
  [[nodiscard]] std::optional<std::string> GetDefaultScaleMode() const;
  void SetDefaultScaleMode(const std::string& defaultScaleMode);
  [[nodiscard]] int GetBaseWidth() const;
  [[nodiscard]] int GetBaseHeight() const;
  void SetBaseWidth(int baseWidth);
  void SetBaseHeight(int baseHeight);
  [[nodiscard]] float GetMinAspectRatio() const;
  void SetMinAspectRatio(float minAspect);
  [[nodiscard]] float GetMaxAspectRatio() const;
  void SetMaxAspectRatio(float maxAspect);
  [[nodiscard]] int GetDefaultWidth() const;
  [[nodiscard]] int GetDefaultHeight() const;
  [[nodiscard]] const std::vector<std::string>& GetAssetScanDirs() const;

  int windowWidth{};
  int windowHeight{};
  float playableAreaWidth{};
  float playableAreaHeight{};

 private:
  template <typename T>
  bool SetValue(const std::unordered_map<std::string, std::string>& config, const std::string& key,
                void (GameConfig::*setter)(T), const std::function<T(const std::string&)>& converter,
                const bool required = false) {
    if (const auto it = config.find(key); it != config.end()) {
      try {
        T value = converter(it->second);
        (this->*setter)(value);
        return true;
      } catch (const std::exception& e) {
        Logger::Error("Error converting config value for key '" + key + "': " + e.what());
        return false;
      }
    }
    if (required) {
      Logger::Error("Required config setting not found: " + key);
      return false;
    }
    Logger::Info("Optional config setting not found: " + key);
    return true;
  }

  template <typename T>
  bool SetValue(const std::unordered_map<std::string, std::string>& config, const std::string& key,
                void (GameConfig::*setter)(T), const bool required = false) {
    static_assert(std::is_same_v<T, const std::string&> || std::is_same_v<T, std::string>,
                  "This SetValue overload is only for setters taking a std::string or const std::string&.");

    if (const auto it = config.find(key); it != config.end()) {
      (this->*setter)(it->second);
      return true;
    }
    if (required) {
      Logger::Error("Required config setting not found: " + key);
      return false;
    }
    Logger::Info("Optional config setting not found: " + key);
    return true;
  }

  bool SetValue(const std::unordered_map<std::string, std::string>& config, const std::string& key,
                void (GameConfig::*setter)(int), const bool required = false) {
    return SetValue<int>(config, key, setter, [](const std::string& s) { return std::stoi(s); }, required);
  }

  bool SetValue(const std::unordered_map<std::string, std::string>& config, const std::string& key,
                void (GameConfig::*setter)(bool), const bool required = false) {
    return SetValue<bool>(
        config, key, setter, [](const std::string& s) { return s == "true" || s == "1" || s == "yes" || s == "on"; },
        required);
  }

  bool SetValue(const std::unordered_map<std::string, std::string>& config, const std::string& key,
                void (GameConfig::*setter)(float), const bool required = false) {
    return SetValue<float>(config, key, setter, [](const std::string& s) { return std::stof(s); }, required);
  }

  void SetAssetPath(const std::string& assetPath);
  void SetGameTitle(const std::string& gameTitle);
  void SetStartupScript(const std::string& startupScript);
  void SetDefaultWidth(int defaultWidth);
  void SetDefaultHeight(int defaultHeight);
  void SetDefaultWindowMode(const std::string& windowMode);
  void SetDefaultFullscreen(bool fullscreen);
  void SetDefaultPresentationMode(const std::string& presentationMode);
  void SetDefaultUiScale(float uiScale);
  void SetDefaultUiScaleMode(const std::string& mode);
  void SetDefaultVSync(bool vsync);
  void SetWindowResizable(bool resizable);
  void SetFpsTarget(int fpsTarget);
  void SetMaxFrameDt(float maxFrameDt);
  void SetFixedStepDt(float fixedStepDt);
  void SetMaxSimStepsPerFrame(int maxSteps);
  void SetHotReloadEnabled(bool enabled);
  void SetHotReloadPollSeconds(float seconds);
  void SetDebugOverlayBackgroundColor(const std::string& color);
  void SetDebugOverlayToggleKey(const std::string& keyName);
  void SetAngleUnit(const std::string& unit);
  void SetRenderQueueCapacity(int capacity);
  void SetRendererBackend(const std::string& backend);
  void SetAssetScanDirs(const std::string& csv);
  // Runtime override of the compile-time default log level. Invoked from LoadConfig; pushes the
  // value straight into spdlog via Logger::SetLevel, so subsequent Logger calls honor it.
  void SetLogLevel(const std::string& logLevel);

  bool has_loaded_config_ = false;

  EngineOptions engine_options_;
  std::string asset_path_;
  std::string game_title_;
  std::string startup_script_;
  std::optional<std::string> default_scaling_mode_;
  std::vector<std::string> asset_scan_dirs_;
  int base_width_ = 0;
  int base_height_ = 0;
  int default_width_ = 0;
  int default_height_ = 0;
  float min_aspect_ratio_ = 0.0F;
  float max_aspect_ratio_ = 0.0F;
};
