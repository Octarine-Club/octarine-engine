#include "Lua/Modules/GameModuleLuaBinding.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <glm/glm.hpp>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetMetadata.h"
#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "ECS/StateInspector.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Game/UserSettings.h"
#include "General/DiagnosticBundle.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/LuaProfiler.h"
#include "General/PerformanceTracker.h"
#include "General/SimRandom.h"
#include "General/ThreadPool.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Renderer/Renderer.h"
#include "Systems/InputSystem.h"

namespace {
using octarine::lua_safe::SafeInt;
using octarine::lua_schema::LuaSchemaRegistry;
constexpr size_t kDefaultMaxDepth = 5;

#ifndef OCTARINE_SHIPPED
bool IsAllowedEnvVar(const std::string_view name) {
  constexpr std::array<std::string_view, 4> kAllowedPrefixes = {"OCT_", "OCTARINE_", "GAME_", "BOT_"};
  return std::ranges::any_of(kAllowedPrefixes,
                             [name](const std::string_view prefix) { return name.starts_with(prefix); });
}

std::string ReadEnvVar(const std::string& name) {
#ifdef _MSC_VER
  char* value = nullptr;
  size_t len = 0;
  const bool ok = _dupenv_s(&value, &len, name.c_str()) == 0 && value != nullptr;
  const std::string result = ok ? std::string(value) : std::string();
  free(value);
  return result;
#else
  const char* value = std::getenv(name.c_str());
  return value ? std::string(value) : std::string();
#endif
}
#endif

octarine::UserSettings* GetOrCreateUserSettings(LuaBindingContext& ctx) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return nullptr;
  if (auto* settings = registry->TryGet<octarine::UserSettings>()) {
    return settings;
  }
  return &registry->Set<octarine::UserSettings>(octarine::UserSettings{});
}

// Recursively formats nested Lua tables up to max_depth for diagnostic logging.
// NOLINTNEXTLINE(misc-no-recursion)
std::string FormatLuaTable(const sol::table& table, size_t indent_level = 0, size_t max_depth = kDefaultMaxDepth) {
  if (indent_level > max_depth) {
    return "{ ... }";
  }
  std::ostringstream result;
  std::string indent(indent_level * 2, ' ');
  std::string inner_indent((indent_level + 1) * 2, ' ');
  result << "{\n";
  for (const auto& kv : table) {
    result << inner_indent;

    if (kv.first.get_type() == sol::type::string) {
      result << kv.first.as<std::string>();
    } else if (kv.first.get_type() == sol::type::number) {
      result << "[" << kv.first.as<double>() << "]";
    } else {
      result << "[" << lua_typename(table.lua_state(), static_cast<int>(kv.first.get_type())) << "]";
    }

    result << " = ";

    if (kv.second.get_type() == sol::type::string) {
      result << "\"" << kv.second.as<std::string>() << "\"";
    } else if (kv.second.get_type() == sol::type::number) {
      result << kv.second.as<double>();
    } else if (kv.second.get_type() == sol::type::boolean) {
      result << (kv.second.as<bool>() ? "true" : "false");
    } else if (kv.second.get_type() == sol::type::table) {
      result << FormatLuaTable(kv.second.as<sol::table>(), indent_level + 1, max_depth);
    } else {
      result << "<" << lua_typename(table.lua_state(), static_cast<int>(kv.second.get_type())) << ">";
    }
    result << ",\n";
  }
  result << indent << "}";
  return result.str();
}

const PerformanceStats* GetPerfStatsFromCtx(LuaBindingContext& ctx) {
  auto* reg = ctx.GetRegistry();
  if (reg == nullptr) return nullptr;
  const auto* engineCtx = reg->TryGet<EngineContext>();
  return engineCtx != nullptr ? engineCtx->perfStats : nullptr;
}

float GetFpsState(LuaBindingContext& ctx) {
  const auto* stats = GetPerfStatsFromCtx(ctx);
  return stats != nullptr ? stats->fps : 0.0F;
}

float GetAvgFpsState(LuaBindingContext& ctx) {
  const auto* stats = GetPerfStatsFromCtx(ctx);
  return stats != nullptr ? stats->avgFps : 0.0F;
}

float GetFrameTimeState(LuaBindingContext& ctx) {
  const auto* stats = GetPerfStatsFromCtx(ctx);
  return stats != nullptr ? stats->frameTimeMs : 0.0F;
}

std::size_t GetEntityCountState(LuaBindingContext& ctx) {
  const auto* stats = GetPerfStatsFromCtx(ctx);
  if (stats != nullptr) {
    return stats->entityCount;
  }
  auto* reg = ctx.GetRegistry();
  return reg != nullptr ? reg->GetUserEntityCount() : 0;
}

std::uint64_t GetMemoryUsageState(LuaBindingContext& ctx, const sol::optional<bool> live) {
  if (live.value_or(false)) {
    return PerformanceTracker::GetLiveMemoryBytes();
  }
  const auto* stats = GetPerfStatsFromCtx(ctx);
  return stats != nullptr ? stats->memoryBytes : 0;
}

sol::table GetPerfStatsTable(sol::this_state ts, LuaBindingContext& ctx) {
  sol::state_view sv(ts);
  sol::table t = sv.create_table();
  const auto* stats = GetPerfStatsFromCtx(ctx);
  if (stats == nullptr) {
    return t;
  }

  t["fps"] = stats->fps;
  t["avg_fps"] = stats->avgFps;
  t["p50_fps"] = stats->p50Fps;
  t["p95_fps"] = stats->p95Fps;
  t["p99_fps"] = stats->p99Fps;
  t["frame_ms"] = stats->frameTimeMs;
  t["avg_frame_ms"] = stats->avgFrameTimeMs;
  t["p95_frame_ms"] = stats->p95FrameTimeMs;
  t["entity_count"] = stats->entityCount;
  t["memory_bytes"] = stats->memoryBytes;
  t["memory_mb"] = stats->memoryMb;
  return t;
}

#ifndef OCTARINE_SHIPPED
void SetDebugGuiState(LuaBindingContext& ctx, const bool enabled) {
  auto& options = ctx.GetRegistry()->Get<GameConfig>().GetEngineOptions();
  options.showDebugGUI = enabled;
  if (!options.showDebugGUI) {
    ctx.ReturnFocusToGame();
  }
}

bool ToggleDebugGuiState(LuaBindingContext& ctx) {
  static uint64_t lastToggleTicks = 0;
  const uint64_t now = SDL_GetTicks();
  if (now >= lastToggleTicks && (now - lastToggleTicks) < 150) {
    return ctx.GetRegistry()->Get<GameConfig>().GetEngineOptions().showDebugGUI;
  }
  lastToggleTicks = now;
  auto& options = ctx.GetRegistry()->Get<GameConfig>().GetEngineOptions();
  options.showDebugGUI = !options.showDebugGUI;
  if (!options.showDebugGUI) {
    ctx.ReturnFocusToGame();
  }
  return options.showDebugGUI;
}
#endif

void BindDiagnostics(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "log_table",
                                 [](const sol::table& table, const sol::optional<std::string>& message) {
                                   std::string prefix = message.has_value() ? (message.value() + ": ") : "";
                                   Logger::InfoLua(prefix + FormatLuaTable(table));
                                 });

  LuaSchemaRegistry::SetFunction(lua, "quit_game", [&ctx]() { ctx.RequestQuit(); });
  LuaSchemaRegistry::SetFunction(lua, "get_fps", [&ctx]() -> float { return GetFpsState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_avg_fps", [&ctx]() -> float { return GetAvgFpsState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_frame_time", [&ctx]() -> float { return GetFrameTimeState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_entity_count", [&ctx]() -> std::size_t { return GetEntityCountState(ctx); });
  LuaSchemaRegistry::SetFunction(
      lua, "get_memory_usage",
      [&ctx](const sol::optional<bool> live) -> std::uint64_t { return GetMemoryUsageState(ctx, live); }, {"live"});
  LuaSchemaRegistry::SetFunction(lua, "get_perf_stats",
                                 [&ctx](sol::this_state ts) -> sol::table { return GetPerfStatsTable(ts, ctx); });
#ifdef OCTARINE_SHIPPED
  LuaSchemaRegistry::SetFunction(lua, "set_debug_gui", [](const bool) -> bool { return false; });
  LuaSchemaRegistry::SetFunction(lua, "toggle_debug_gui", []() -> bool { return false; });
  LuaSchemaRegistry::SetFunction(lua, "is_debug_gui_visible", []() -> bool { return false; });
#else
  LuaSchemaRegistry::SetFunction(lua, "set_debug_gui", [&ctx](const bool enabled) { SetDebugGuiState(ctx, enabled); });
  LuaSchemaRegistry::SetFunction(lua, "toggle_debug_gui", [&ctx]() -> bool { return ToggleDebugGuiState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "is_debug_gui_visible", [&ctx]() -> bool {
    const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
    return gameConfig != nullptr && gameConfig->GetEngineOptions().showDebugGUI;
  });
#endif
}

void SetSimSubstepsState(LuaBindingContext& ctx, const int substeps) {
  if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
    gameConfig->GetEngineOptions().simSubSteps = std::clamp(substeps, 1, 64);
  }
}

int GetSimSubstepsState(LuaBindingContext& ctx) {
  const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
  return gameConfig != nullptr ? gameConfig->GetEngineOptions().simSubSteps : 1;
}

void SetFixedDtState(LuaBindingContext& ctx, const double dt) {
  if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
    gameConfig->GetEngineOptions().fixedStepDt = std::max(0.0F, static_cast<float>(dt));
  }
}

double GetFixedDtState(LuaBindingContext& ctx) {
  const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
  return gameConfig != nullptr ? static_cast<double>(gameConfig->GetEngineOptions().fixedStepDt) : 0.0;
}

void SetTimeScaleState(LuaBindingContext& ctx, const double scale) {
  if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
    const float value = std::isfinite(scale) ? static_cast<float>(scale) : 0.0F;
    gameConfig->GetEngineOptions().timeScale = std::clamp(value, 0.0F, 8.0F);
  }
}

double GetTimeScaleState(LuaBindingContext& ctx) {
  const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
  return gameConfig != nullptr ? static_cast<double>(gameConfig->GetEngineOptions().timeScale) : 1.0;
}

void SetMaxFrameDtState(LuaBindingContext& ctx, const double sec) {
  auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
  if (gameConfig == nullptr || !std::isfinite(sec) || sec <= 0.0) {
    return;
  }
  gameConfig->GetEngineOptions().maxFrameDt = std::clamp(static_cast<float>(sec), 0.001F, 1.0F);
}

double GetMaxFrameDtState(LuaBindingContext& ctx) {
  const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
  return gameConfig != nullptr ? static_cast<double>(gameConfig->GetEngineOptions().maxFrameDt) : 0.10;
}

void BindSubsteppingAndDt(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "set_sim_substeps",
                                 [&ctx](const int substeps) { SetSimSubstepsState(ctx, substeps); });
  LuaSchemaRegistry::SetFunction(lua, "get_sim_substeps", [&ctx]() -> int { return GetSimSubstepsState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_fixed_dt", [&ctx](const double dt) { SetFixedDtState(ctx, dt); });
  LuaSchemaRegistry::SetFunction(lua, "get_fixed_dt", [&ctx]() -> double { return GetFixedDtState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_time_scale", [&ctx](const double scale) { SetTimeScaleState(ctx, scale); });
  LuaSchemaRegistry::SetFunction(lua, "get_time_scale", [&ctx]() -> double { return GetTimeScaleState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_frame_dt", [&ctx]() -> double {
    const auto* timing = ctx.GetRegistry()->TryGet<FrameTimingState>();
    return timing != nullptr ? static_cast<double>(timing->frameDt) : 0.0;
  });
  LuaSchemaRegistry::SetFunction(lua, "get_sim_dt", [&ctx]() -> double {
    const auto* timing = ctx.GetRegistry()->TryGet<FrameTimingState>();
    return timing != nullptr ? static_cast<double>(timing->simDt) : 0.0;
  });
  LuaSchemaRegistry::SetFunction(lua, "get_sim_alpha", [&ctx]() -> double {
    const auto* timing = ctx.GetRegistry()->TryGet<FrameTimingState>();
    return timing != nullptr ? static_cast<double>(timing->simAlpha) : 0.0;
  });
  LuaSchemaRegistry::SetFunction(lua, "set_max_frame_dt", [&ctx](const double sec) { SetMaxFrameDtState(ctx, sec); });
  LuaSchemaRegistry::SetFunction(lua, "get_max_frame_dt", [&ctx]() -> double { return GetMaxFrameDtState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_sim_seed", [](const double seed) {
    constexpr double kMinI64 = -9223372036854775808.0;
    constexpr double kMaxI64Exclusive = 9223372036854775808.0;
    if (!std::isfinite(seed) || seed < kMinI64 || seed >= kMaxI64Exclusive) {
      sim_random::Seed(0U);
      return;
    }
    sim_random::Seed(static_cast<uint32_t>(static_cast<int64_t>(seed)));
  });
}

void SetFpsTargetValue(LuaBindingContext& ctx, const int fps) {
  const int clamped = std::max(0, fps);
  if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
    gameConfig->GetEngineOptions().fpsTarget = clamped;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->fpsTarget = clamped;
  }
}

void BindExecutionEnvironment(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "set_deterministic", [&ctx](const bool enabled) {
    ThreadPool::SetForceSerial(enabled);
    if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
      gameConfig->GetEngineOptions().deterministic = enabled;
    }
  });

  LuaSchemaRegistry::SetFunction(lua, "is_deterministic", []() -> bool { return ThreadPool::IsForceSerial(); });

  LuaSchemaRegistry::SetFunction(lua, "set_fps_target", [&ctx](const int fps) { SetFpsTargetValue(ctx, fps); });

  LuaSchemaRegistry::SetFunction(lua, "get_fps_target", [&ctx]() -> int {
    if (const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
      return gameConfig->GetEngineOptions().fpsTarget;
    }
    if (const auto* settings = GetOrCreateUserSettings(ctx); settings && settings->fpsTarget.has_value()) {
      return *settings->fpsTarget;
    }
    return 0;
  });

  LuaSchemaRegistry::SetFunction(lua, "set_headless", [&ctx](const bool enabled) {
    if (auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>()) {
      auto& opts = gameConfig->GetEngineOptions();
      opts.headless = enabled;
      if (enabled) {
        opts.fpsTarget = 0;
        opts.audioEnabled = false;
      }
    }
  });

  LuaSchemaRegistry::SetFunction(lua, "is_headless", [&ctx]() -> bool {
    const auto* gameConfig = ctx.GetRegistry()->TryGet<GameConfig>();
    if (!gameConfig) return false;
    return gameConfig->GetEngineOptions().headless;
  });
}

void BindStateInspection(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "get_state_hash", [&ctx]() -> std::string {
    const uint64_t hash = octarine::inspect::StateInspector::ComputeStateHash(*ctx.GetRegistry());
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
  });

#ifdef OCTARINE_SHIPPED
  LuaSchemaRegistry::SetFunction(lua, "write_state_dump", [](const std::string&) -> bool { return false; });
  LuaSchemaRegistry::SetFunction(lua, "get_env",
                                 [](const std::string&) -> sol::optional<std::string> { return sol::nullopt; });
  LuaSchemaRegistry::SetFunction(lua, "write_project_file",
                                 [](const std::string&, const std::string&) -> bool { return false; });
#else
  LuaSchemaRegistry::SetFunction(lua, "write_state_dump", [&ctx](const std::string& relativePath) -> bool {
    const std::string root = ctx.GetProjectPath();
    if (root.empty()) return false;
    const std::string fullPath = file_sandbox::Resolve(root, relativePath);
    if (fullPath.empty()) return false;
    return file_sandbox::WriteFileAtomic(fullPath,
                                         octarine::inspect::StateInspector::DumpCanonicalState(*ctx.GetRegistry()));
  });

  LuaSchemaRegistry::SetFunction(lua, "get_env", [](const std::string& name) -> sol::optional<std::string> {
    if (!IsAllowedEnvVar(name)) {
      Logger::Warn("get_env: '" + name + "' rejected (allowed prefixes: OCT_, OCTARINE_, GAME_, BOT_)");
      return sol::nullopt;
    }
    std::string val = ReadEnvVar(name);
    if (val.empty()) return sol::nullopt;
    return val;
  });

  LuaSchemaRegistry::SetFunction(lua, "write_project_file",
                                 [&ctx](const std::string& relativePath, const std::string& contents) -> bool {
                                   const std::string root = ctx.GetProjectPath();
                                   if (root.empty()) return false;
                                   const std::string fullPath = file_sandbox::Resolve(root, relativePath);
                                   if (fullPath.empty()) return false;
                                   return file_sandbox::WriteFileAtomic(fullPath, contents);
                                 });
#endif
}

void UpdateCameraViewportOnResize(CameraComponent* camera, const GameConfig& config, const int logicalW,
                                  const int logicalH) {
  if (camera == nullptr) return;
  const float prevCenterX = camera->viewport.x + camera->viewport.w * 0.5f;
  const float prevCenterY = camera->viewport.y + camera->viewport.h * 0.5f;
  const float zoom = camera->zoom > 0.05f ? camera->zoom : 1.0f;
  camera->viewport.w = static_cast<float>(logicalW) / zoom;
  camera->viewport.h = static_cast<float>(logicalH) / zoom;
  camera->viewport.x = prevCenterX - camera->viewport.w * 0.5f;
  camera->viewport.y = prevCenterY - camera->viewport.h * 0.5f;
  if (config.playableAreaWidth > 0.0f && config.playableAreaHeight > 0.0f) {
    const float maxX = std::max(0.0f, config.playableAreaWidth - camera->viewport.w);
    const float maxY = std::max(0.0f, config.playableAreaHeight - camera->viewport.h);
    camera->viewport.x = std::clamp(camera->viewport.x, 0.0f, maxX);
    camera->viewport.y = std::clamp(camera->viewport.y, 0.0f, maxY);
  }
}

void BindWorldAndCamera(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "set_game_map_dimensions", [&ctx](const double width, const double height) {
    auto& gameConfig = ctx.GetRegistry()->Get<GameConfig>();
    gameConfig.playableAreaHeight = static_cast<float>(height);
    gameConfig.playableAreaWidth = static_cast<float>(width);
  });

  LuaSchemaRegistry::SetFunction(lua, "get_game_map_dimensions", [&ctx]() {
    const auto& gameConfig = ctx.GetRegistry()->Get<GameConfig>();
    return glm::vec2(gameConfig.playableAreaWidth, gameConfig.playableAreaHeight);
  });

  LuaSchemaRegistry::SetFunction(lua, "get_game_map_dimensions_xy", [&ctx]() -> std::tuple<float, float> {
    const auto& gameConfig = ctx.GetRegistry()->Get<GameConfig>();
    return {gameConfig.playableAreaWidth, gameConfig.playableAreaHeight};
  });

  LuaSchemaRegistry::SetFunction(lua, "get_camera_position", [&ctx]() {
    const auto& camera = ctx.GetRegistry()->Get<CameraComponent>();
    return glm::vec2(camera.viewport.x, camera.viewport.y);
  });

  LuaSchemaRegistry::SetFunction(lua, "get_camera_position_xy", [&ctx]() -> std::tuple<float, float> {
    const auto& camera = ctx.GetRegistry()->Get<CameraComponent>();
    return {camera.viewport.x, camera.viewport.y};
  });

  LuaSchemaRegistry::SetFunction(lua, "set_camera_zoom", [&ctx](const double zoom) {
    auto* registry = ctx.GetRegistry();
    auto* camera = registry->TryGet<CameraComponent>();
    if (!camera) return;
    camera->zoom = std::clamp(static_cast<float>(zoom), 0.1f, 10.0f);
    if (const auto* gameConfig = registry->TryGet<GameConfig>()) {
      UpdateCameraViewportOnResize(camera, *gameConfig, gameConfig->windowWidth, gameConfig->windowHeight);
    }
  });

  LuaSchemaRegistry::SetFunction(lua, "get_camera_zoom", [&ctx]() -> double {
    const auto* camera = ctx.GetRegistry()->TryGet<CameraComponent>();
    if (!camera) return 1.0;
    return static_cast<double>(camera->zoom);
  });

  LuaSchemaRegistry::SetFunction(
      lua, "set_layer_y_sort",
      [&ctx](const int layer, const bool enabled, const sol::optional<float> bandPxOpt) -> bool {
        if (layer < 0 || std::cmp_greater_equal(layer, RenderQueue::kMaxConfiguredLayers)) return false;
        auto* registry = ctx.GetRegistry();
        if (registry == nullptr) return false;
        auto* rq = registry->TryGet<RenderQueue>();
        if (rq == nullptr) return false;
        rq->SetLayerYSort(static_cast<unsigned int>(layer), enabled, bandPxOpt.value_or(RenderKey::kDefaultYBandPx));
        return true;
      });
}

SDL_Window* TryGetWindow(LuaBindingContext& ctx) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return nullptr;
#ifndef OCTARINE_PLATFORM_MOBILE
  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver != nullptr && std::string_view(driver) == "dummy") {
    return nullptr;
  }
#endif
  if (const auto* engineCtx = registry->TryGet<EngineContext>()) {
    return engineCtx->sdlWindow;
  }
  return nullptr;
}

SDL_Renderer* TryGetRenderer(LuaBindingContext& ctx) {
  if (auto* r = ctx.GetRenderer()) return r;
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return nullptr;
  if (const auto* engineCtx = registry->TryGet<EngineContext>()) {
    return engineCtx->sdlRenderer;
  }
  return nullptr;
}

bool MoveWindowToDisplay([[maybe_unused]] SDL_Window* window, [[maybe_unused]] int displayIndex) {
#ifdef OCTARINE_PLATFORM_MOBILE
  return false;
#else
  if (window == nullptr) return false;
  int count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&count);
  if (displays == nullptr || displayIndex < 0 || displayIndex >= count) {
    if (displays != nullptr) SDL_free(displays);
    return false;
  }

  const SDL_DisplayID targetDisplay = displays[displayIndex];
  SDL_free(displays);

  SDL_Rect usableBounds{0, 0, 0, 0};
  if (!SDL_GetDisplayUsableBounds(targetDisplay, &usableBounds)) {
    SDL_GetDisplayBounds(targetDisplay, &usableBounds);
  }

  int w = 0;
  int h = 0;
  SDL_GetWindowSize(window, &w, &h);
  if (w <= 0 || h <= 0) {
    w = 1280;
    h = 720;
  }
  const int x = usableBounds.x + (usableBounds.w - w) / 2;
  const int y = usableBounds.y + (usableBounds.h - h) / 2;

  SDL_SetWindowPosition(window, x, y);
  return true;
#endif
}

bool GetFullscreenState(LuaBindingContext& ctx) {
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->GetEffectiveWindowMode() != WindowMode::Windowed;
  }
  if (auto* window = TryGetWindow(ctx)) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
  }
  return false;
}

WindowMode GetWindowModeState(LuaBindingContext& ctx) {
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->GetEffectiveWindowMode();
  }
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return config->GetEngineOptions().windowMode;
  }
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if ((flags & SDL_WINDOW_FULLSCREEN) == 0) {
      return WindowMode::Windowed;
    }
    return SDL_GetWindowFullscreenMode(window) != nullptr ? WindowMode::ExclusiveFullscreen
                                                          : WindowMode::BorderlessFullscreen;
  }
#endif
  return WindowMode::Windowed;
}

void ApplyLiveWindowMode([[maybe_unused]] LuaBindingContext& ctx, [[maybe_unused]] const WindowMode mode) {
#ifndef OCTARINE_PLATFORM_MOBILE
  auto* window = TryGetWindow(ctx);
  if (window == nullptr) return;
  const auto* settings = GetOrCreateUserSettings(ctx);
  const auto* config = ctx.GetRegistry()->TryGet<GameConfig>();
  const int defW =
      (config != nullptr && config->HasLoadedConfig()) ? config->GetDefaultWidth() : Constants::kDefaultWindowWidth;
  const int defH =
      (config != nullptr && config->HasLoadedConfig()) ? config->GetDefaultHeight() : Constants::kDefaultWindowHeight;
  if (settings != nullptr) {
    settings->ApplyToWindow(window, defW, defH);
  } else {
    SDL_SetWindowFullscreen(window, mode != WindowMode::Windowed);
  }
#endif
}

bool SetWindowModeState(LuaBindingContext& ctx, const std::string_view modeStr) {
  const auto parsed = ParseWindowMode(modeStr);
  if (!parsed.has_value()) {
    Logger::Warn("set_window_mode: unknown mode '" + std::string(modeStr) +
                 "' (expected windowed|borderless|exclusive)");
    return false;
  }
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().windowMode = *parsed;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->SetWindowMode(*parsed);
  }
  ApplyLiveWindowMode(ctx, *parsed);
  return true;
}

void SetFullscreenState(LuaBindingContext& ctx, const bool enabled) {
  const WindowMode targetMode = enabled ? WindowMode::BorderlessFullscreen : WindowMode::Windowed;
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().windowMode = targetMode;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->SetWindowMode(targetMode);
  }
  ApplyLiveWindowMode(ctx, targetMode);
}

int GetCurrentDisplayIndexState(LuaBindingContext& ctx);
std::tuple<int, int> GetWindowSizeState(LuaBindingContext& ctx);

namespace {
#ifndef OCTARINE_PLATFORM_MOBILE
std::optional<std::tuple<int, int, double>> QueryWindowDisplayMode(SDL_Window* window) {
  if (window == nullptr) return std::nullopt;
  const SDL_DisplayID displayId = SDL_GetDisplayForWindow(window);
  const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(displayId);
  if (mode != nullptr && mode->w > 0 && mode->h > 0) {
    return std::tuple<int, int, double>{mode->w, mode->h,
                                        mode->refresh_rate > 0.0F ? static_cast<double>(mode->refresh_rate) : 60.0};
  }
  return std::nullopt;
}
#endif

std::optional<std::tuple<int, int, double>> GetDisplayModeFallback(LuaBindingContext& ctx) {
#ifndef OCTARINE_PLATFORM_MOBILE
  if (const auto mode = QueryWindowDisplayMode(TryGetWindow(ctx))) {
    return mode;
  }
#endif
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    const int defW = config->HasLoadedConfig() ? config->GetDefaultWidth() : Constants::kDefaultWindowWidth;
    const int defH = config->HasLoadedConfig() ? config->GetDefaultHeight() : Constants::kDefaultWindowHeight;
    return std::tuple<int, int, double>{defW, defH, 0.0};
  }
  return std::nullopt;
}

void SyncLogicalDimensionsOnPresentationMode(LuaBindingContext& ctx, GameConfig& config, const PresentationMode mode) {
  int outPixelW = 0;
  int outPixelH = 0;
  if (auto* window = TryGetWindow(ctx)) {
    SDL_GetWindowSizeInPixels(window, &outPixelW, &outPixelH);
  } else if (auto* renderer = TryGetRenderer(ctx)) {
    SDL_GetRenderOutputSize(renderer, &outPixelW, &outPixelH);
  }
  if (outPixelW <= 0 || outPixelH <= 0) return;

  const auto [logicalW, logicalH] =
      Renderer::ComputeLogicalSceneSize(config.GetBaseWidth(), config.GetBaseHeight(), outPixelW, outPixelH, mode,
                                        config.GetMinAspectRatio(), config.GetMaxAspectRatio());

  if (logicalW != config.windowWidth || logicalH != config.windowHeight) {
    config.windowWidth = logicalW;
    config.windowHeight = logicalH;
    UpdateCameraViewportOnResize(ctx.GetRegistry()->TryGet<CameraComponent>(), config, logicalW, logicalH);
  }
}

std::tuple<int, int> GetBaseResolutionState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return {config->GetBaseWidth(), config->GetBaseHeight()};
  }
  return {Constants::kDefaultWindowWidth, Constants::kDefaultWindowHeight};
}

std::tuple<int, int> GetLogicalSizeState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return {config->windowWidth > 0 ? config->windowWidth : config->GetBaseWidth(),
            config->windowHeight > 0 ? config->windowHeight : config->GetBaseHeight()};
  }
  return {Constants::kDefaultWindowWidth, Constants::kDefaultWindowHeight};
}

std::tuple<int, int> GetDisplaySizeState(LuaBindingContext& ctx, const sol::optional<SafeInt<int>>& displayIndex) {
  const int rawIdx = displayIndex.has_value() ? displayIndex->value : -1;
  const int targetIdx = rawIdx >= 0 ? rawIdx : GetCurrentDisplayIndexState(ctx);
  int count = 0;
  if (SDL_DisplayID* displays = SDL_GetDisplays(&count)) {
    if (targetIdx >= 0 && targetIdx < count) {
      SDL_Rect rect{};
      if (SDL_GetDisplayBounds(displays[targetIdx], &rect) && rect.w > 0 && rect.h > 0) {
        SDL_free(displays);
        return {rect.w, rect.h};
      }
    }
    SDL_free(displays);
  }
  return GetWindowSizeState(ctx);
}
}  // namespace

std::tuple<int, int, double> GetFullscreenResolutionState(LuaBindingContext& ctx) {
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    if (settings->fullscreenWidth > 0 && settings->fullscreenHeight > 0) {
      return {settings->fullscreenWidth, settings->fullscreenHeight,
              static_cast<double>(settings->fullscreenRefreshRate)};
    }
  }
  if (const auto fallback = GetDisplayModeFallback(ctx)) {
    return *fallback;
  }
  return {Constants::kDefaultWindowWidth, Constants::kDefaultWindowHeight, 0.0};
}

bool SetFullscreenResolutionState(LuaBindingContext& ctx, const int w, const int h, const float refreshRate) {
  if (w <= 0 || h <= 0) return false;
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->fullscreenWidth = w;
    settings->fullscreenHeight = h;
    settings->fullscreenRefreshRate = std::max(0.0F, refreshRate);
    if (settings->GetEffectiveWindowMode() == WindowMode::ExclusiveFullscreen) {
      ApplyLiveWindowMode(ctx, WindowMode::ExclusiveFullscreen);
    }
  }
  return true;
}

PresentationMode GetPresentationModeState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return config->GetEngineOptions().presentationMode;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx); settings && settings->presentationMode.has_value()) {
    return *settings->presentationMode;
  }
  return PresentationMode::Letterbox;
}

bool SetPresentationModeState(LuaBindingContext& ctx, const std::string_view modeStr) {
  const auto parsed = ParsePresentationMode(modeStr);
  if (!parsed.has_value()) {
    Logger::Warn("set_presentation_mode: unknown mode '" + std::string(modeStr) +
                 "' (expected letterbox|integer_scale|stretch|expand)");
    return false;
  }
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().presentationMode = *parsed;
    SyncLogicalDimensionsOnPresentationMode(ctx, *config, *parsed);
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->presentationMode = parsed;
  }
  return true;
}

std::string GetTextureScaleModeState(LuaBindingContext& ctx) {
  if (const auto* settings = GetOrCreateUserSettings(ctx);
      settings && settings->textureScaleMode.has_value() && !settings->textureScaleMode->empty()) {
    return *settings->textureScaleMode;
  }
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>(); config && config->HasLoadedConfig()) {
    if (const auto defaultMode = config->GetDefaultScaleMode(); defaultMode.has_value()) {
      if (const auto parsed = ParseScaleModeString(*defaultMode)) {
        return toScaleModeString(*parsed);
      }
    }
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx);
      settings && !settings->builtInDefaults.textureScaleMode.empty()) {
    return settings->builtInDefaults.textureScaleMode;
  }
  return "nearest";
}

bool SetTextureScaleModeState(LuaBindingContext& ctx, const std::string_view modeStr) {
  const auto parsed = ParseScaleModeString(modeStr);
  if (!parsed.has_value()) {
    Logger::Warn("set_texture_scale_mode: unknown mode '" + std::string(modeStr) +
                 "' (expected nearest|pixelart|linear)");
    return false;
  }
  const std::string canonical = toScaleModeString(*parsed);
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->SetDefaultScaleMode(canonical);
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->textureScaleMode = canonical;
  }
  if (auto* assetManager = ctx.GetRegistry()->TryGet<AssetManager>()) {
    assetManager->SetDefaultScaleMode(canonical);
  }
  return true;
}

bool GetVSyncState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return config->GetEngineOptions().vsync;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx); settings && settings->vsync.has_value()) {
    return *settings->vsync;
  }
  return false;
}

bool SetVSyncState(LuaBindingContext& ctx, const bool enabled) {
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().vsync = enabled;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->vsync = enabled;
  }
  if (auto* renderer = TryGetRenderer(ctx)) {
    Renderer::ApplyVSync(renderer, enabled);
  }
  return true;
}

bool GetWindowResizableState(LuaBindingContext& ctx) {
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_RESIZABLE) != 0;
  }
#endif
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return config->GetEngineOptions().windowResizable;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx); settings && settings->windowResizable.has_value()) {
    return *settings->windowResizable;
  }
  return true;
}

void SetWindowResizableState(LuaBindingContext& ctx, const bool resizable) {
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().windowResizable = resizable;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->windowResizable = resizable;
  }
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    SDL_SetWindowResizable(window, resizable);
  }
#endif
}

bool GetMaximizedState(LuaBindingContext& ctx) {
  if (auto* window = TryGetWindow(ctx)) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->maximized;
  }
  return false;
}

void SetMaximizedState(LuaBindingContext& ctx, const bool enabled) {
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->maximized = enabled;
  }
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    if (enabled) {
      SDL_MaximizeWindow(window);
    } else {
      SDL_RestoreWindow(window);
    }
    if (auto* settings = GetOrCreateUserSettings(ctx)) {
      settings->CaptureWindow(window);
    }
  }
#endif
}

std::tuple<int, int> GetWindowSizeState(LuaBindingContext& ctx) {
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    if (settings->windowWidth > 0 && settings->windowHeight > 0) {
      return {settings->windowWidth, settings->windowHeight};
    }
    if (settings->builtInDefaults.windowWidth > 0 && settings->builtInDefaults.windowHeight > 0) {
      return {settings->builtInDefaults.windowWidth, settings->builtInDefaults.windowHeight};
    }
  }
  if (auto* window = TryGetWindow(ctx)) {
    int w = 0;
    int h = 0;
    SDL_GetWindowSize(window, &w, &h);
    return {w, h};
  }
  return {Constants::kDefaultWindowWidth, Constants::kDefaultWindowHeight};
}

void SetWindowSizeState(LuaBindingContext& ctx, const int w, const int h) {
  if (w <= 0 || h <= 0) return;
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->windowWidth = w;
    settings->windowHeight = h;
  }
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    SDL_SetWindowSize(window, w, h);
    SDL_SyncWindow(window);
  }
#endif
}

std::tuple<int, int> GetWindowPositionState(LuaBindingContext& ctx) {
  if (auto* window = TryGetWindow(ctx)) {
    int x = 0;
    int y = 0;
    SDL_GetWindowPosition(window, &x, &y);
    return {x, y};
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return {settings->windowX, settings->windowY};
  }
  return {0, 0};
}

void SetWindowPositionState(LuaBindingContext& ctx, const int x, const int y) {
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->windowX = x;
    settings->windowY = y;
    settings->hasWindowPlacement = true;
  }
#ifndef OCTARINE_PLATFORM_MOBILE
  if (auto* window = TryGetWindow(ctx)) {
    SDL_SetWindowPosition(window, x, y);
    if (auto* settings = GetOrCreateUserSettings(ctx)) {
      settings->CaptureWindow(window);
    }
  }
#endif
}

std::optional<int> FindWindowDisplayIndex(SDL_Window* window) {
  if (window == nullptr) return std::nullopt;
  const SDL_DisplayID dispID = SDL_GetDisplayForWindow(window);
  if (dispID == 0) return std::nullopt;
  int count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&count);
  if (displays == nullptr) return std::nullopt;
  std::optional<int> found;
  for (int i = 0; i < count; ++i) {
    if (displays[i] == dispID) {
      found = i;
      break;
    }
  }
  SDL_free(displays);
  return found;
}

int GetCurrentDisplayIndexState(LuaBindingContext& ctx) {
  if (const auto idx = FindWindowDisplayIndex(TryGetWindow(ctx))) {
    return *idx;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx); settings && settings->displayIndex >= 0) {
    return settings->displayIndex;
  }
  return 0;
}

std::string GetCurrentDisplayNameState(LuaBindingContext& ctx) {
  if (auto* window = TryGetWindow(ctx)) {
    const SDL_DisplayID dispID = SDL_GetDisplayForWindow(window);
    if (dispID != 0) {
      if (const char* name = SDL_GetDisplayName(dispID)) {
        return name;
      }
    }
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->displayName;
  }
  return "";
}

bool SetWindowDisplayState(LuaBindingContext& ctx, const int displayIndex) {
  if (displayIndex < 0) return false;
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->displayIndex = displayIndex;
  }
  auto* window = TryGetWindow(ctx);
  if (window == nullptr) return true;
  const bool ok = MoveWindowToDisplay(window, displayIndex);
  if (ok) {
    if (auto* settings = GetOrCreateUserSettings(ctx)) {
      settings->CaptureWindow(window);
    }
  }
  return ok;
}

float GetMasterVolumeState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return config->GetEngineOptions().masterVolume;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->masterVolume;
  }
  return 1.0F;
}

void SetMasterVolumeState(LuaBindingContext& ctx, const float volume) {
  const float clamped = std::clamp(volume, 0.0F, 1.0F);
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().masterVolume = clamped;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->masterVolume = clamped;
  }
}

bool GetAudioMutedState(LuaBindingContext& ctx) {
  if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    return !config->GetEngineOptions().audioEnabled;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    return settings->audioMuted;
  }
  return false;
}

void SetAudioMutedState(LuaBindingContext& ctx, const bool muted) {
  if (auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
    config->GetEngineOptions().audioEnabled = !muted;
  }
  if (auto* settings = GetOrCreateUserSettings(ctx)) {
    settings->audioMuted = muted;
  }
}

bool SaveSettingsToDisk(LuaBindingContext& ctx) {
  auto* settings = GetOrCreateUserSettings(ctx);
  if (settings == nullptr) return false;
  const auto* config = ctx.GetRegistry()->TryGet<GameConfig>();
  const bool isHeadless = config != nullptr && config->GetEngineOptions().headless;
  if (!isHeadless) {
    if (auto* window = TryGetWindow(ctx)) {
      settings->CaptureWindow(window);
    }
    if (config != nullptr) {
      settings->masterVolume = config->GetEngineOptions().masterVolume;
      settings->audioMuted = !config->GetEngineOptions().audioEnabled;
    }
  }
  const std::string savePath = ctx.GetSaveDataPath();
  return settings->Save(savePath);
}

sol::object SettingValueToLuaObject(const sol::state_view& lua, const octarine::UserSettings::SettingValue& val) {
  if (std::holds_alternative<bool>(val)) {
    return sol::make_object(lua, std::get<bool>(val));
  }
  if (std::holds_alternative<int64_t>(val)) {
    return sol::make_object(lua, std::get<int64_t>(val));
  }
  if (std::holds_alternative<double>(val)) {
    return sol::make_object(lua, std::get<double>(val));
  }
  return sol::make_object(lua, std::get<std::string>(val));
}

std::optional<octarine::UserSettings::SettingValue> LuaObjectToSettingValue(const sol::object& obj) {
  if (obj.get_type() == sol::type::boolean) {
    return obj.as<bool>();
  }
  if (obj.get_type() == sol::type::number) {
    const double d = obj.as<double>();
    if (const auto i = octarine::lua_safe::TryObjectToIntegral<int64_t>(obj);
        i.has_value() && static_cast<double>(*i) == d) {
      return *i;
    }
    return d;
  }
  if (obj.get_type() == sol::type::string) {
    return obj.as<std::string>();
  }
  return std::nullopt;
}

std::string NormalizeBuiltInKey(std::string_view key) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 30> kAliases = {{
      {"window.fullscreen", "fullscreen"},
      {"window.mode", "window_mode"},
      {"window.window_mode", "window_mode"},
      {"mode", "window_mode"},
      {"window.maximized", "maximized"},
      {"window.width", "window_width"},
      {"window.height", "window_height"},
      {"window.x", "window_x"},
      {"window.y", "window_y"},
      {"window.fullscreen_width", "fullscreen_width"},
      {"window.fullscreen_height", "fullscreen_height"},
      {"window.fullscreen_refresh_rate", "fullscreen_refresh_rate"},
      {"window.refresh_rate", "fullscreen_refresh_rate"},
      {"window.presentation_mode", "presentation_mode"},
      {"engine.presentation_mode", "presentation_mode"},
      {"window.texture_scale_mode", "texture_scale_mode"},
      {"engine.texture_scale_mode", "texture_scale_mode"},
      {"scale_mode", "texture_scale_mode"},
      {"window.vsync", "vsync"},
      {"engine.vsync", "vsync"},
      {"window.resizable", "window_resizable"},
      {"window.window_resizable", "window_resizable"},
      {"resizable", "window_resizable"},
      {"window.display_index", "display_index"},
      {"window.display_name", "display_name"},
      {"audio.master_volume", "master_volume"},
      {"audio.muted", "audio_muted"},
      {"audio.audio_muted", "audio_muted"},
      {"muted", "audio_muted"},
      {"engine.fps_target", "fps_target"},
  }};
  for (const auto& [alias, canonical] : kAliases) {
    if (key == alias) return std::string(canonical);
  }
  return std::string(key);
}

bool TryGetBuiltInFullscreenAndPresentation(LuaBindingContext& ctx, const std::string& key, const sol::state_view& lua,
                                            sol::object& out) {
  if (key == "window_mode") {
    out = sol::make_object(lua, std::string(WindowModeToString(GetWindowModeState(ctx))));
    return true;
  }
  if (key == "fullscreen_width") {
    out = sol::make_object(lua, std::get<0>(GetFullscreenResolutionState(ctx)));
    return true;
  }
  if (key == "fullscreen_height") {
    out = sol::make_object(lua, std::get<1>(GetFullscreenResolutionState(ctx)));
    return true;
  }
  if (key == "fullscreen_refresh_rate") {
    out = sol::make_object(lua, std::get<2>(GetFullscreenResolutionState(ctx)));
    return true;
  }
  if (key == "presentation_mode") {
    out = sol::make_object(lua, std::string(PresentationModeToString(GetPresentationModeState(ctx))));
    return true;
  }
  if (key == "texture_scale_mode") {
    out = sol::make_object(lua, GetTextureScaleModeState(ctx));
    return true;
  }
  if (key == "vsync") {
    out = sol::make_object(lua, GetVSyncState(ctx));
    return true;
  }
  if (key == "window_resizable") {
    out = sol::make_object(lua, GetWindowResizableState(ctx));
    return true;
  }
  return false;
}

bool TryGetBuiltInWindowSetting(LuaBindingContext& ctx, const std::string& key, const sol::state_view& lua,
                                sol::object& out) {
  if (TryGetBuiltInFullscreenAndPresentation(ctx, key, lua, out)) {
    return true;
  }
  if (key == "fullscreen") {
    out = sol::make_object(lua, GetFullscreenState(ctx));
    return true;
  }
  if (key == "maximized") {
    out = sol::make_object(lua, GetMaximizedState(ctx));
    return true;
  }
  if (key == "window_width") {
    out = sol::make_object(lua, std::get<0>(GetWindowSizeState(ctx)));
    return true;
  }
  if (key == "window_height") {
    out = sol::make_object(lua, std::get<1>(GetWindowSizeState(ctx)));
    return true;
  }
  if (key == "window_x") {
    out = sol::make_object(lua, std::get<0>(GetWindowPositionState(ctx)));
    return true;
  }
  if (key == "window_y") {
    out = sol::make_object(lua, std::get<1>(GetWindowPositionState(ctx)));
    return true;
  }
  if (key == "display_index") {
    out = sol::make_object(lua, GetCurrentDisplayIndexState(ctx));
    return true;
  }
  if (key == "display_name") {
    out = sol::make_object(lua, GetCurrentDisplayNameState(ctx));
    return true;
  }
  return false;
}

bool TryGetBuiltInSetting(LuaBindingContext& ctx, std::string_view rawKey, const sol::state_view& lua,
                          sol::object& out) {
  const std::string key = NormalizeBuiltInKey(rawKey);
  if (TryGetBuiltInWindowSetting(ctx, key, lua, out)) {
    return true;
  }
  if (key == "master_volume") {
    out = sol::make_object(lua, static_cast<double>(GetMasterVolumeState(ctx)));
    return true;
  }
  if (key == "audio_muted") {
    out = sol::make_object(lua, GetAudioMutedState(ctx));
    return true;
  }
  if (key == "fps_target") {
    if (const auto* config = ctx.GetRegistry()->TryGet<GameConfig>()) {
      out = sol::make_object(lua, config->GetEngineOptions().fpsTarget);
      return true;
    }
    const auto* s = GetOrCreateUserSettings(ctx);
    out = sol::make_object(lua, (s && s->fpsTarget.has_value()) ? *s->fpsTarget : 0);
    return true;
  }
  return false;
}

bool TrySetBuiltInBool(LuaBindingContext& ctx, const std::string& key, const sol::object& val, bool& handled) {
  if (key != "fullscreen" && key != "maximized" && key != "audio_muted" && key != "vsync" &&
      key != "window_resizable") {
    handled = false;
    return false;
  }
  handled = true;
  if (val.get_type() != sol::type::boolean) return false;
  const bool b = val.as<bool>();
  if (key == "fullscreen") SetFullscreenState(ctx, b);
  if (key == "maximized") SetMaximizedState(ctx, b);
  if (key == "audio_muted") SetAudioMutedState(ctx, b);
  if (key == "vsync") SetVSyncState(ctx, b);
  if (key == "window_resizable") SetWindowResizableState(ctx, b);
  return true;
}

bool TrySetBuiltInString(LuaBindingContext& ctx, const std::string& key, const sol::object& val, bool& handled) {
  if (key != "window_mode" && key != "presentation_mode" && key != "texture_scale_mode") {
    handled = false;
    return false;
  }
  handled = true;
  if (val.get_type() != sol::type::string) return false;
  const std::string s = val.as<std::string>();
  if (key == "window_mode") return SetWindowModeState(ctx, s);
  if (key == "texture_scale_mode") return SetTextureScaleModeState(ctx, s);
  return SetPresentationModeState(ctx, s);
}

void ApplyFullscreenDimensionSetting(LuaBindingContext& ctx, const std::string& key, const int intVal) {
  auto [curW, curH, curHz] = GetFullscreenResolutionState(ctx);
  SetFullscreenResolutionState(ctx, key == "fullscreen_width" ? intVal : curW,
                               key == "fullscreen_height" ? intVal : curH, static_cast<float>(curHz));
}

void ApplyWindowDimensionOrPosSetting(LuaBindingContext& ctx, const std::string& key, const int intVal) {
  if (key == "window_width" || key == "window_height") {
    auto [curW, curH] = GetWindowSizeState(ctx);
    const int safeW = curW > 0 ? curW : 1280;
    const int safeH = curH > 0 ? curH : 720;
    SetWindowSizeState(ctx, key == "window_width" ? intVal : safeW, key == "window_height" ? intVal : safeH);
    return;
  }
  if (key == "fullscreen_width" || key == "fullscreen_height") {
    ApplyFullscreenDimensionSetting(ctx, key, intVal);
    return;
  }
  auto [curX, curY] = GetWindowPositionState(ctx);
  SetWindowPositionState(ctx, key == "window_x" ? intVal : curX, key == "window_y" ? intVal : curY);
}

bool TrySetBuiltInNumber(LuaBindingContext& ctx, const std::string& key, const sol::object& val, bool& handled) {
  if (key != "master_volume" && key != "fps_target" && key != "display_index" && key != "window_width" &&
      key != "window_height" && key != "window_x" && key != "window_y" && key != "fullscreen_width" &&
      key != "fullscreen_height" && key != "fullscreen_refresh_rate") {
    handled = false;
    return false;
  }
  handled = true;
  if (val.get_type() != sol::type::number) return false;
  if (key == "master_volume") {
    SetMasterVolumeState(ctx, static_cast<float>(val.as<double>()));
    return true;
  }
  if (key == "fullscreen_refresh_rate") {
    auto [curW, curH, _] = GetFullscreenResolutionState(ctx);
    return SetFullscreenResolutionState(ctx, curW, curH, static_cast<float>(val.as<double>()));
  }
  const auto intOpt = octarine::lua_safe::TryObjectToIntegral<int>(val);
  if (!intOpt.has_value()) {
    return false;
  }
  const int intVal = *intOpt;
  if (key == "fps_target") {
    SetFpsTargetValue(ctx, intVal);
    return true;
  }
  if (key == "display_index") {
    return SetWindowDisplayState(ctx, intVal);
  }
  ApplyWindowDimensionOrPosSetting(ctx, key, intVal);
  return true;
}

constexpr std::array<std::string_view, 19> kBuiltInSettingKeys = {"fullscreen",
                                                                  "window_mode",
                                                                  "maximized",
                                                                  "window_width",
                                                                  "window_height",
                                                                  "window_x",
                                                                  "window_y",
                                                                  "fullscreen_width",
                                                                  "fullscreen_height",
                                                                  "fullscreen_refresh_rate",
                                                                  "presentation_mode",
                                                                  "texture_scale_mode",
                                                                  "vsync",
                                                                  "window_resizable",
                                                                  "display_index",
                                                                  "display_name",
                                                                  "master_volume",
                                                                  "audio_muted",
                                                                  "fps_target"};

bool IsBuiltInSettingKey(std::string_view rawKey) {
  const std::string key = NormalizeBuiltInKey(rawKey);
  return std::ranges::find(kBuiltInSettingKeys, key) != kBuiltInSettingKeys.end();
}

bool TryGetBuiltInDefaultWindow(const octarine::UserSettings::BuiltInDefaults& d, const std::string& key,
                                const sol::state_view& lua, sol::object& out) {
  if (key == "fullscreen") {
    out = sol::make_object(lua, d.windowMode != WindowMode::Windowed);
    return true;
  }
  if (key == "window_mode") {
    out = sol::make_object(lua, std::string(WindowModeToString(d.windowMode)));
    return true;
  }
  if (key == "maximized") {
    out = sol::make_object(lua, false);
    return true;
  }
  if (key == "window_width" || key == "fullscreen_width") {
    out = sol::make_object(lua, d.windowWidth);
    return true;
  }
  if (key == "window_height" || key == "fullscreen_height") {
    out = sol::make_object(lua, d.windowHeight);
    return true;
  }
  if (key == "fullscreen_refresh_rate") {
    out = sol::make_object(lua, 0.0);
    return true;
  }
  if (key == "presentation_mode") {
    out = sol::make_object(lua, std::string(PresentationModeToString(d.presentationMode)));
    return true;
  }
  if (key == "texture_scale_mode") {
    out = sol::make_object(lua, d.textureScaleMode);
    return true;
  }
  if (key == "vsync") {
    out = sol::make_object(lua, d.vsync);
    return true;
  }
  if (key == "window_resizable") {
    out = sol::make_object(lua, d.windowResizable);
    return true;
  }
  return false;
}

bool TryGetBuiltInDefault(LuaBindingContext& ctx, std::string_view rawKey, const sol::state_view& lua,
                          sol::object& out) {
  const auto* settings = GetOrCreateUserSettings(ctx);
  if (settings == nullptr) return false;
  const auto& d = settings->builtInDefaults;
  const std::string key = NormalizeBuiltInKey(rawKey);
  if (TryGetBuiltInDefaultWindow(d, key, lua, out)) {
    return true;
  }
  if (key == "master_volume") {
    out = sol::make_object(lua, static_cast<double>(d.masterVolume));
    return true;
  }
  if (key == "audio_muted") {
    out = sol::make_object(lua, d.audioMuted);
    return true;
  }
  if (key == "fps_target") {
    out = sol::make_object(lua, d.fpsTarget);
    return true;
  }
  return false;
}

void CopySettingsToEngineOptions(const octarine::UserSettings& settings, EngineOptions& opts) {
  opts.windowMode = settings.GetEffectiveWindowMode();
  opts.presentationMode = settings.presentationMode.value_or(settings.builtInDefaults.presentationMode);
  opts.vsync = settings.vsync.value_or(settings.builtInDefaults.vsync);
  opts.windowResizable = settings.windowResizable.value_or(settings.builtInDefaults.windowResizable);
  opts.masterVolume = settings.masterVolume;
  opts.audioEnabled = !settings.audioMuted;
  opts.fpsTarget = settings.fpsTarget.value_or(settings.builtInDefaults.fpsTarget);
}

void ApplyTextureScaleSetting(Registry& registry, const octarine::UserSettings& settings) {
  const std::string& texScale = (settings.textureScaleMode.has_value() && !settings.textureScaleMode->empty())
                                    ? *settings.textureScaleMode
                                    : settings.builtInDefaults.textureScaleMode;
  if (texScale.empty()) return;
  if (auto* config = registry.TryGet<GameConfig>()) {
    config->SetDefaultScaleMode(texScale);
  }
  if (auto* assetManager = registry.TryGet<AssetManager>()) {
    assetManager->SetDefaultScaleMode(texScale);
  }
}

void SyncEngineOptionsFromSettings(LuaBindingContext& ctx) {
  const auto* settings = GetOrCreateUserSettings(ctx);
  Registry* reg = ctx.GetRegistry();
  if (settings == nullptr || reg == nullptr) return;
  if (auto* config = reg->TryGet<GameConfig>()) {
    CopySettingsToEngineOptions(*settings, config->GetEngineOptions());
  }
  ApplyTextureScaleSetting(*reg, *settings);
  if (auto* window = TryGetWindow(ctx)) {
    const auto* config = reg->TryGet<GameConfig>();
    const int defW =
        (config != nullptr && config->HasLoadedConfig()) ? config->GetDefaultWidth() : Constants::kDefaultWindowWidth;
    const int defH =
        (config != nullptr && config->HasLoadedConfig()) ? config->GetDefaultHeight() : Constants::kDefaultWindowHeight;
    settings->ApplyToWindow(window, defW, defH);
  }
  if (auto* renderer = TryGetRenderer(ctx)) {
    Renderer::ApplyVSync(renderer, GetVSyncState(ctx));
  }
}

// Recursively flattens nested Lua tables into dot-separated setting keys up to kDefaultMaxDepth.
// NOLINTNEXTLINE(misc-no-recursion)
bool DefineSettingsFromTable(octarine::UserSettings& settings, const sol::table& tbl, const std::string& prefix,
                             size_t depth = 0) {
  if (depth > kDefaultMaxDepth) return false;
  bool allOk = true;
  for (const auto& [k, v] : tbl) {
    if (k.get_type() != sol::type::string) continue;
    const std::string keyName = prefix.empty() ? k.as<std::string>() : (prefix + "." + k.as<std::string>());
    if (v.get_type() == sol::type::table) {
      allOk &= DefineSettingsFromTable(settings, v.as<sol::table>(), keyName, depth + 1);
      continue;
    }
    if (const auto parsed = LuaObjectToSettingValue(v)) {
      settings.DefineSetting(keyName, *parsed);
    } else {
      Logger::Warn("settings.define: unsupported default value type for key '" + keyName + "'");
      allOk = false;
    }
  }
  return allOk;
}

bool HandleSettingsDefine(LuaBindingContext& ctx, const sol::object& keyOrTable, const sol::object& defaultValue) {
  auto* settings = GetOrCreateUserSettings(ctx);
  if (settings == nullptr) return false;

  if (keyOrTable.get_type() == sol::type::table) {
    return DefineSettingsFromTable(*settings, keyOrTable.as<sol::table>(), "");
  }
  if (keyOrTable.get_type() == sol::type::string) {
    const std::string key = keyOrTable.as<std::string>();
    const auto parsed = LuaObjectToSettingValue(defaultValue);
    if (!parsed.has_value()) {
      Logger::Warn("settings.define: unsupported default value type for key '" + key + "'");
      return false;
    }
    settings->DefineSetting(key, *parsed);
    return true;
  }
  Logger::Warn("settings.define: expected (key, default_value) or (defaults_table)");
  return false;
}

sol::object HandleSettingsGet(LuaBindingContext& ctx, const std::string& key, const sol::object& fallback,
                              sol::this_state s) {
  sol::state_view lua(s);
  sol::object builtIn = sol::lua_nil;
  if (TryGetBuiltInSetting(ctx, key, lua, builtIn)) {
    return builtIn;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    if (const auto val = settings->GetSetting(key)) {
      return SettingValueToLuaObject(lua, *val);
    }
  }
  return fallback.valid() ? fallback : sol::make_object(lua, sol::lua_nil);
}

bool HandleSettingsSet(LuaBindingContext& ctx, const std::string& key, const sol::object& value) {
  const std::string normKey = NormalizeBuiltInKey(key);
  bool handled = false;
  if (TrySetBuiltInBool(ctx, normKey, value, handled)) return true;
  if (handled) {
    Logger::Warn("settings.set: expected boolean for built-in key '" + key + "'");
    return false;
  }
  if (TrySetBuiltInString(ctx, normKey, value, handled)) return true;
  if (handled) {
    Logger::Warn("settings.set: expected valid string for built-in key '" + key + "'");
    return false;
  }
  if (TrySetBuiltInNumber(ctx, normKey, value, handled)) return true;
  if (handled) {
    Logger::Warn("settings.set: expected number for built-in key '" + key + "'");
    return false;
  }

  auto* settings = GetOrCreateUserSettings(ctx);
  if (settings == nullptr) return false;
  const auto parsed = LuaObjectToSettingValue(value);
  if (!parsed.has_value()) {
    Logger::Warn("settings.set: unsupported value type for key '" + key + "'");
    return false;
  }
  return settings->SetSetting(key, *parsed);
}

sol::table HandleSettingsGetAll(LuaBindingContext& ctx, sol::this_state s) {
  sol::state_view lua(s);
  sol::table out = lua.create_table();

  for (const auto k : kBuiltInSettingKeys) {
    sol::object val = sol::lua_nil;
    if (TryGetBuiltInSetting(ctx, k, lua, val)) {
      out[std::string(k)] = val;
    }
  }

  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    for (const auto& [k, v] : settings->defaultSettings) {
      out[k] = SettingValueToLuaObject(lua, v);
    }
    for (const auto& [k, v] : settings->customSettings) {
      out[k] = SettingValueToLuaObject(lua, v);
    }
  }
  return out;
}

sol::object HandleSettingsGetDefault(LuaBindingContext& ctx, const std::string& key, sol::this_state s) {
  sol::state_view luaView(s);
  sol::object builtInDef = sol::lua_nil;
  if (TryGetBuiltInDefault(ctx, key, luaView, builtInDef)) {
    return builtInDef;
  }
  if (const auto* settings = GetOrCreateUserSettings(ctx)) {
    if (const auto defVal = settings->GetDefaultSetting(key)) {
      return SettingValueToLuaObject(luaView, *defVal);
    }
  }
  return sol::make_object(luaView, sol::lua_nil);
}

void BindUserSettings(sol::state& lua, LuaBindingContext& ctx) {
  sol::table settingsTbl = lua.create_table();

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "define",
                                 [&ctx](const sol::object& keyOrTable, const sol::object& defaultVal) -> bool {
                                   return HandleSettingsDefine(ctx, keyOrTable, defaultVal);
                                 });

  LuaSchemaRegistry::SetFunction(
      settingsTbl, "settings", "get",
      [&ctx](const std::string& key, const sol::object& fallback, sol::this_state s) -> sol::object {
        return HandleSettingsGet(ctx, key, fallback, s);
      });

  LuaSchemaRegistry::SetFunction(
      settingsTbl, "settings", "set",
      [&ctx](const std::string& key, const sol::object& value) -> bool { return HandleSettingsSet(ctx, key, value); });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "has", [&ctx](const std::string& key) -> bool {
    if (IsBuiltInSettingKey(key)) return true;
    const auto* settings = GetOrCreateUserSettings(ctx);
    return settings != nullptr && settings->HasSetting(key);
  });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "get_default",
                                 [&ctx](const std::string& key, sol::this_state s) -> sol::object {
                                   return HandleSettingsGetDefault(ctx, key, s);
                                 });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "reset",
                                 [&ctx](const std::string& key, sol::this_state s) -> sol::object {
                                   if (auto* settings = GetOrCreateUserSettings(ctx)) {
                                     static_cast<void>(settings->ResetSetting(key));
                                     SyncEngineOptionsFromSettings(ctx);
                                   }
                                   return HandleSettingsGet(ctx, key, sol::lua_nil, s);
                                 });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "reset_all", [&ctx]() {
    if (auto* settings = GetOrCreateUserSettings(ctx)) {
      settings->ResetAllSettings();
      SyncEngineOptionsFromSettings(ctx);
    }
  });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "get_all",
                                 [&ctx](sol::this_state s) -> sol::table { return HandleSettingsGetAll(ctx, s); });

  LuaSchemaRegistry::SetFunction(settingsTbl, "settings", "save", [&ctx]() -> bool { return SaveSettingsToDisk(ctx); });

  lua["settings"] = settingsTbl;

  LuaSchemaRegistry::SetFunction(
      lua, "get_user_setting",
      [&ctx](const std::string& key, const sol::optional<std::string>& defaultValue) -> std::string {
        const auto* settings = GetOrCreateUserSettings(ctx);
        if (settings == nullptr) return defaultValue.value_or("");
        return settings->GetCustomSetting(key, defaultValue.value_or(""));
      });

  LuaSchemaRegistry::SetFunction(
      lua, "set_user_setting",
      [&ctx](const std::string& key, const sol::object& value) -> bool { return HandleSettingsSet(ctx, key, value); });

  LuaSchemaRegistry::SetFunction(lua, "save_user_settings", [&ctx]() -> bool { return SaveSettingsToDisk(ctx); });
}

sol::table BuildDisplayEntryTable(sol::state_view& lua, const SDL_DisplayID dispID, const int index,
                                  const SDL_DisplayID primaryID) {
  sol::table entry = lua.create_table();
  entry.set("index", index);
  const char* name = SDL_GetDisplayName(dispID);
  entry.set("name", (name != nullptr && name[0] != '\0') ? std::string(name) : ("Display " + std::to_string(index)));

  SDL_Rect bounds{0, 0, 1920, 1080};
  SDL_GetDisplayBounds(dispID, &bounds);
  SDL_Rect usable{0, 0, bounds.w, bounds.h};
  if (!SDL_GetDisplayUsableBounds(dispID, &usable)) {
    usable = bounds;
  }
  entry.set("x", bounds.x);
  entry.set("y", bounds.y);
  entry.set("width", bounds.w);
  entry.set("height", bounds.h);
  entry.set("usable_width", usable.w);
  entry.set("usable_height", usable.h);

  const SDL_DisplayMode* curMode = SDL_GetCurrentDisplayMode(dispID);
  if (curMode == nullptr) {
    curMode = SDL_GetDesktopDisplayMode(dispID);
  }
  entry.set("refresh_rate", (curMode != nullptr && curMode->refresh_rate > 0.0F) ? curMode->refresh_rate : 60.0F);
  const float scale = SDL_GetDisplayContentScale(dispID);
  entry.set("content_scale", scale > 0.0F ? scale : 1.0F);
  entry.set("is_primary", dispID == primaryID);
  return entry;
}

sol::table GetDisplaysLuaTable(sol::this_state s) {
  sol::state_view lua(s);
  sol::table out = lua.create_table();
  int count = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&count);
  if (displays != nullptr && count > 0) {
    const SDL_DisplayID primaryID = SDL_GetPrimaryDisplay();
    for (int i = 0; i < count; ++i) {
      out[i + 1] = BuildDisplayEntryTable(lua, displays[i], i, primaryID != 0 ? primaryID : displays[0]);
    }
    SDL_free(displays);
    return out;
  }
  if (displays != nullptr) SDL_free(displays);

  // Fallback synthetic primary display for headless / uninitialized test environments.
  sol::table fallback = lua.create_table();
  fallback.set("index", 0);
  fallback.set("name", "Primary Display");
  fallback.set("x", 0);
  fallback.set("y", 0);
  fallback.set("width", 1920);
  fallback.set("height", 1080);
  fallback.set("usable_width", 1920);
  fallback.set("usable_height", 1080);
  fallback.set("refresh_rate", 60.0);
  fallback.set("content_scale", 1.0);
  fallback.set("is_primary", true);
  out[1] = fallback;
  return out;
}

struct DisplayModeRecord {
  int width = 0;
  int height = 0;
  int refreshHzRounded = 60;
  float refreshRate = 60.0F;
  float pixelDensity = 1.0F;
};

void AppendUniqueDisplayMode(std::vector<DisplayModeRecord>& records, const SDL_DisplayMode* m) {
  if (m == nullptr || m->w <= 0 || m->h <= 0) return;
  const float hz = m->refresh_rate > 0.0F ? m->refresh_rate : 60.0F;
  const int hzInt = static_cast<int>(std::lround(hz));
  const bool duplicate = std::ranges::any_of(records, [&](const DisplayModeRecord& r) {
    return r.width == m->w && r.height == m->h && r.refreshHzRounded == hzInt;
  });
  if (!duplicate) {
    records.push_back({m->w, m->h, hzInt, hz, m->pixel_density > 0.0F ? m->pixel_density : 1.0F});
  }
}

void SortDisplayModesDescending(std::vector<DisplayModeRecord>& records) {
  std::ranges::sort(records, [](const DisplayModeRecord& a, const DisplayModeRecord& b) {
    if (a.width != b.width) return a.width > b.width;
    if (a.height != b.height) return a.height > b.height;
    return a.refreshRate > b.refreshRate;
  });
}

std::vector<DisplayModeRecord> QuerySdlDisplayModes(const int displayIndex) {
  std::vector<DisplayModeRecord> records;
  int dispCount = 0;
  SDL_DisplayID* displays = SDL_GetDisplays(&dispCount);
  if (displays == nullptr || dispCount <= 0) {
    SDL_free(displays);
    return records;
  }
  const SDL_DisplayID targetDisp = displays[std::clamp(displayIndex, 0, dispCount - 1)];
  SDL_free(displays);

  int modeCount = 0;
  SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(targetDisp, &modeCount);
  if (modes == nullptr) return records;

  for (int i = 0; i < modeCount; ++i) {
    AppendUniqueDisplayMode(records, modes[i]);
  }
  SDL_free(reinterpret_cast<void*>(modes));
  SortDisplayModesDescending(records);
  return records;
}

sol::table GetDisplayModesLuaTable(LuaBindingContext& ctx, const sol::optional<SafeInt<int>>& displayIndexOpt,
                                   sol::this_state s) {
  sol::state_view lua(s);
  const int displayIndex = displayIndexOpt.has_value() ? displayIndexOpt->value : GetCurrentDisplayIndexState(ctx);
  auto records = QuerySdlDisplayModes(displayIndex);
  if (records.empty()) {
    records = {
        {3840, 2160, 60, 60.0F, 1.0F}, {2560, 1440, 60, 60.0F, 1.0F}, {1920, 1080, 60, 60.0F, 1.0F},
        {1600, 900, 60, 60.0F, 1.0F},  {1280, 720, 60, 60.0F, 1.0F},
    };
  }
  sol::table out = lua.create_table();
  for (size_t i = 0; i < records.size(); ++i) {
    sol::table entry = lua.create_table();
    entry.set("width", records[i].width);
    entry.set("height", records[i].height);
    entry.set("refresh_rate", static_cast<double>(records[i].refreshRate));
    entry.set("pixel_density", static_cast<double>(records[i].pixelDensity));
    out[i + 1] = entry;
  }
  return out;
}

bool IsWindowFocusedState(LuaBindingContext& ctx) {
  if (auto* registry = ctx.GetRegistry()) {
    if (const auto* input = registry->TryGet<InputSystem>()) {
      return input->IsWindowFocused();
    }
  }
  return true;
}

bool IsWindowMinimizedState(LuaBindingContext& ctx) {
  if (auto* registry = ctx.GetRegistry()) {
    if (const auto* input = registry->TryGet<InputSystem>()) {
      return input->IsWindowMinimized();
    }
  }
  return false;
}

uint64_t RegisterWindowFocusChangedState(LuaBindingContext& ctx, sol::protected_function cb) {
  if (auto* registry = ctx.GetRegistry()) {
    if (auto* input = registry->TryGet<InputSystem>()) {
      return input->AddOnWindowFocusChanged(std::move(cb));
    }
  }
  return 0;
}

void SetCursorVisibleState(LuaBindingContext& ctx, const bool visible) {
  if (auto* registry = ctx.GetRegistry()) {
    if (auto* input = registry->TryGet<InputSystem>()) {
      input->SetCursorVisible(visible);
      return;
    }
  }
  if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0) {
    if (visible) {
      SDL_ShowCursor();
    } else {
      SDL_HideCursor();
    }
  }
}

bool GetCursorVisibleState(LuaBindingContext& ctx) {
  if (auto* registry = ctx.GetRegistry()) {
    if (const auto* input = registry->TryGet<InputSystem>()) {
      return input->IsCursorVisible();
    }
  }
  return true;
}

bool SetSystemCursorState(LuaBindingContext& ctx, const std::string& name) {
  if (auto* registry = ctx.GetRegistry()) {
    if (auto* input = registry->TryGet<InputSystem>()) {
      return input->SetSystemCursor(name);
    }
  }
  return false;
}

bool SetCustomCursorState(LuaBindingContext& ctx, const std::string& assetOrPath,
                          const sol::optional<SafeInt<int>> hotX, const sol::optional<SafeInt<int>> hotY) {
  if (auto* registry = ctx.GetRegistry()) {
    if (auto* input = registry->TryGet<InputSystem>()) {
      const auto* assetManager = registry->TryGet<AssetManager>();
      return input->SetCustomCursor(assetOrPath, hotX.has_value() ? hotX->value : 0, hotY.has_value() ? hotY->value : 0,
                                    assetManager, ctx.GetProjectPath());
    }
  }
  return false;
}

void ResetCursorState(LuaBindingContext& ctx) {
  if (auto* registry = ctx.GetRegistry()) {
    if (auto* input = registry->TryGet<InputSystem>()) {
      input->ResetCursor();
    }
  }
}

void BindCursorApi(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "set_cursor_visible",
                                 [&ctx](const bool visible) { SetCursorVisibleState(ctx, visible); });
  LuaSchemaRegistry::SetFunction(lua, "is_cursor_visible", [&ctx]() -> bool { return GetCursorVisibleState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_system_cursor",
                                 [&ctx](const std::string& name) -> bool { return SetSystemCursorState(ctx, name); });
  LuaSchemaRegistry::SetFunction(lua, "set_custom_cursor",
                                 [&ctx](const std::string& assetOrPath, const sol::optional<SafeInt<int>> hotX,
                                        const sol::optional<SafeInt<int>> hotY) -> bool {
                                   return SetCustomCursorState(ctx, assetOrPath, hotX, hotY);
                                 });
  LuaSchemaRegistry::SetFunction(lua, "reset_cursor", [&ctx]() { ResetCursorState(ctx); });
}

void BindWindowAndDisplay(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "is_fullscreen", [&ctx]() -> bool { return GetFullscreenState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_fullscreen",
                                 [&ctx](const bool enabled) { SetFullscreenState(ctx, enabled); });
  LuaSchemaRegistry::SetFunction(lua, "get_window_mode", [&ctx]() -> std::string {
    return std::string(WindowModeToString(GetWindowModeState(ctx)));
  });
  LuaSchemaRegistry::SetFunction(lua, "set_window_mode",
                                 [&ctx](const std::string& mode) -> bool { return SetWindowModeState(ctx, mode); });
  LuaSchemaRegistry::SetFunction(lua, "get_fullscreen_resolution", [&ctx]() -> std::tuple<int, int, double> {
    return GetFullscreenResolutionState(ctx);
  });
  LuaSchemaRegistry::SetFunction(lua, "set_fullscreen_resolution",
                                 [&ctx](const int w, const int h, const sol::optional<double>& refreshRate) -> bool {
                                   return SetFullscreenResolutionState(ctx, w, h,
                                                                       static_cast<float>(refreshRate.value_or(0.0)));
                                 });
  LuaSchemaRegistry::SetFunction(lua, "get_presentation_mode", [&ctx]() -> std::string {
    return std::string(PresentationModeToString(GetPresentationModeState(ctx)));
  });
  LuaSchemaRegistry::SetFunction(lua, "set_presentation_mode", [&ctx](const std::string& mode) -> bool {
    return SetPresentationModeState(ctx, mode);
  });
  LuaSchemaRegistry::SetFunction(lua, "get_texture_scale_mode",
                                 [&ctx]() -> std::string { return GetTextureScaleModeState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_texture_scale_mode", [&ctx](const std::string& mode) -> bool {
    return SetTextureScaleModeState(ctx, mode);
  });
  LuaSchemaRegistry::SetFunction(lua, "get_vsync", [&ctx]() -> bool { return GetVSyncState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_vsync",
                                 [&ctx](const bool enabled) -> bool { return SetVSyncState(ctx, enabled); });
  LuaSchemaRegistry::SetFunction(lua, "is_window_resizable", [&ctx]() -> bool { return GetWindowResizableState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_window_resizable",
                                 [&ctx](const bool resizable) { SetWindowResizableState(ctx, resizable); });
  LuaSchemaRegistry::SetFunction(lua, "is_maximized", [&ctx]() -> bool { return GetMaximizedState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_maximized", [&ctx](const bool enabled) { SetMaximizedState(ctx, enabled); });
  LuaSchemaRegistry::SetFunction(lua, "is_window_focused", [&ctx]() -> bool { return IsWindowFocusedState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "is_window_minimized", [&ctx]() -> bool { return IsWindowMinimizedState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "on_window_focus_changed", [&ctx](sol::protected_function cb) -> uint64_t {
    return RegisterWindowFocusChangedState(ctx, std::move(cb));
  });
  LuaSchemaRegistry::SetFunction(lua, "get_window_size",
                                 [&ctx]() -> std::tuple<int, int> { return GetWindowSizeState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_window_size",
                                 [&ctx](const int w, const int h) { SetWindowSizeState(ctx, w, h); });
  LuaSchemaRegistry::SetFunction(lua, "get_base_resolution",
                                 [&ctx]() -> std::tuple<int, int> { return GetBaseResolutionState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_logical_size",
                                 [&ctx]() -> std::tuple<int, int> { return GetLogicalSizeState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_display_size",
                                 [&ctx](const sol::optional<SafeInt<int>>& displayIndex) -> std::tuple<int, int> {
                                   return GetDisplaySizeState(ctx, displayIndex);
                                 });
  LuaSchemaRegistry::SetFunction(lua, "get_window_position",
                                 [&ctx]() -> std::tuple<int, int> { return GetWindowPositionState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_window_position",
                                 [&ctx](const int x, const int y) { SetWindowPositionState(ctx, x, y); });

  LuaSchemaRegistry::SetFunction(lua, "get_display_count", []() -> int {
    int count = 0;
    if (SDL_DisplayID* displays = SDL_GetDisplays(&count)) {
      SDL_free(displays);
      return count;
    }
    return 0;
  });

  LuaSchemaRegistry::SetFunction(lua, "get_displays",
                                 [](sol::this_state s) -> sol::table { return GetDisplaysLuaTable(s); });
  LuaSchemaRegistry::SetFunction(
      lua, "get_display_modes",
      [&ctx](const sol::optional<SafeInt<int>>& displayIndex, sol::this_state s) -> sol::table {
        return GetDisplayModesLuaTable(ctx, displayIndex, s);
      });
  LuaSchemaRegistry::SetFunction(lua, "get_current_display_index",
                                 [&ctx]() -> int { return GetCurrentDisplayIndexState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "get_current_display_name",
                                 [&ctx]() -> std::string { return GetCurrentDisplayNameState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_window_display", [&ctx](const int displayIndex) -> bool {
    return SetWindowDisplayState(ctx, displayIndex);
  });
  LuaSchemaRegistry::SetFunction(lua, "get_render_target_size", [&ctx]() -> std::tuple<float, float> {
    int logicalW = Constants::kDefaultWindowWidth;
    int logicalH = Constants::kDefaultWindowHeight;
    PresentationMode mode = PresentationMode::Expand;
    bool headless = false;
    if (auto* registry = ctx.GetRegistry()) {
      if (const auto* config = registry->TryGet<GameConfig>()) {
        logicalW = std::max(1, config->windowWidth);
        logicalH = std::max(1, config->windowHeight);
        const auto& opts = config->GetEngineOptions();
        mode = opts.presentationMode;
        headless = opts.headless;
      }
    }
    if (headless) {
      return {static_cast<float>(logicalW), static_cast<float>(logicalH)};
    }
    const auto [w, h] = Renderer::ComputeCompositeSize(logicalW, logicalH, ctx.GetRenderer(), mode);
    return {w, h};
  });
}

void BindAudioSettings(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "get_master_volume", [&ctx]() -> float { return GetMasterVolumeState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_master_volume",
                                 [&ctx](const float volume) { SetMasterVolumeState(ctx, volume); });
  LuaSchemaRegistry::SetFunction(lua, "is_audio_muted", [&ctx]() -> bool { return GetAudioMutedState(ctx); });
  LuaSchemaRegistry::SetFunction(lua, "set_audio_muted", [&ctx](const bool muted) { SetAudioMutedState(ctx, muted); });
  LuaSchemaRegistry::SetFunction(lua, "get_mute_in_background", [&ctx]() -> bool {
    if (auto* registry = ctx.GetRegistry()) {
      if (const auto* config = registry->TryGet<GameConfig>()) {
        return config->GetEngineOptions().muteInBackground;
      }
    }
    return true;
  });
  LuaSchemaRegistry::SetFunction(lua, "set_mute_in_background", [&ctx](const bool enabled) {
    if (auto* registry = ctx.GetRegistry()) {
      if (auto* config = registry->TryGet<GameConfig>()) {
        config->GetEngineOptions().muteInBackground = enabled;
      }
    }
  });
}

bool IsSafeHttpsUrl(const std::string& url) {
  if (url.size() < 10 || url.size() > 2048) return false;
  if (!url.starts_with("https://")) return false;
  return std::ranges::none_of(url, [](const char ch) {
    const auto byte = static_cast<unsigned char>(ch);
    return byte <= 0x20 || ch == 0x7f;
  });
}

bool IsHeadlessMode(const LuaBindingContext& ctx) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return false;
  const auto* config = registry->TryGet<GameConfig>();
  return config != nullptr && config->GetEngineOptions().headless;
}

#ifndef OCTARINE_SHIPPED
std::atomic<bool>& VerifyFailedFlag() noexcept {
  constinit static std::atomic<bool> failed{false};
  return failed;
}

void InstallVerifyBindings(sol::state& lua, LuaBindingContext& ctx) {
  VerifyFailedFlag().store(false, std::memory_order_relaxed);
  LuaSchemaRegistry::SetFunction(lua, "mark_verify_failed", [&ctx](const std::string& reason) {
    VerifyFailedFlag().store(true, std::memory_order_relaxed);
    Logger::Error("[VERIFY_FAILED] " + reason);
    ctx.MarkFatalError();
    ctx.RequestQuit();
  });
  LuaSchemaRegistry::SetFunction(lua, "has_verify_failed",
                                 []() -> bool { return VerifyFailedFlag().load(std::memory_order_relaxed); });
}
#endif

void BindPlatformAndBuild(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "get_system_time", []() -> double {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration<double>(now.time_since_epoch()).count();
  });

  LuaSchemaRegistry::SetFunction(lua, "get_timestamp_string", []() -> std::string {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmBuf{};
#if defined(_WIN32)
    localtime_s(&tmBuf, &tt);
#else
    localtime_r(&tt, &tmBuf);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmBuf);
    return {buf};
  });

  LuaSchemaRegistry::SetFunction(lua, "open_external_url", [&ctx](const std::string& url) -> bool {
    if (!IsSafeHttpsUrl(url) || IsHeadlessMode(ctx)) return false;
    return SDL_OpenURL(url.c_str());
  });

  LuaSchemaRegistry::SetFunction(lua, "set_clipboard_text", [&ctx](const std::string& text) -> bool {
    if (text.empty() || text.size() > 1024 || IsHeadlessMode(ctx)) return false;
    return SDL_SetClipboardText(text.c_str());
  });

#ifdef OCTARINE_SHIPPED
  lua["oct_shipped"] = true;
  LuaSchemaRegistry::SetFunction(lua, "is_shipped_build", []() -> bool { return true; });
#else
  lua["oct_shipped"] = false;
  LuaSchemaRegistry::SetFunction(lua, "is_shipped_build", []() -> bool { return false; });
  InstallVerifyBindings(lua, ctx);
#endif
}

#ifndef OCTARINE_SHIPPED
octarine::LuaScriptHotReloadTracker* EnsureHotReloadTracker(LuaBindingContext& ctx) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return nullptr;
  if (auto* tracker = registry->TryGet<octarine::LuaScriptHotReloadTracker>()) {
    return tracker;
  }
  return &registry->Set<octarine::LuaScriptHotReloadTracker>(octarine::LuaScriptHotReloadTracker{});
}

sol::table PollTrackedScripts(sol::this_state s, LuaBindingContext& ctx, const sol::optional<double> dtOpt) {
  sol::state_view luaView(s);
  sol::table out = luaView.create_table();
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return out;
  const auto* config = registry->TryGet<GameConfig>();
  if (config == nullptr || !config->GetEngineOptions().hotReloadEnabled) return out;
  auto* tracker = EnsureHotReloadTracker(ctx);
  if (tracker == nullptr) return out;
  const auto dt = static_cast<float>(dtOpt.value_or(0.0));
  const float pollInterval = config->GetEngineOptions().hotReloadPollSeconds;
  const auto changed = tracker->Poll(luaView, dt, pollInterval);
  for (std::size_t i = 0; i < changed.size(); ++i) {
    out[i + 1] = changed[i];
  }
  return out;
}

void SetHotReloadOnReload(LuaBindingContext& ctx, const sol::object& fnObj) {
  auto* tracker = EnsureHotReloadTracker(ctx);
  if (tracker == nullptr) return;
  if (fnObj.is<sol::protected_function>()) {
    tracker->SetOnReload(fnObj.as<sol::protected_function>());
  } else {
    tracker->ClearOnReload();
  }
}

bool ReloadTrackedModule(sol::this_state s, LuaBindingContext& ctx, const std::string& absPath) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return false;
  const auto* config = registry->TryGet<GameConfig>();
  if (config == nullptr || !config->GetEngineOptions().hotReloadEnabled) return false;
  return octarine::LuaScriptHotReloadTracker::ReloadModule(sol::state_view(s), absPath);
}
#endif

bool SetHotReloadEnabled(LuaBindingContext& ctx, const bool enabled) {
#ifdef OCTARINE_SHIPPED
  (void)ctx;
  (void)enabled;
  return false;
#else
  auto* registry = ctx.GetRegistry();
  auto* config = registry != nullptr ? registry->TryGet<GameConfig>() : nullptr;
  if (config == nullptr) return false;
  config->GetEngineOptions().hotReloadEnabled = enabled;
  return config->GetEngineOptions().hotReloadEnabled;
#endif
}

bool IsHotReloadEnabled(LuaBindingContext& ctx) {
#ifdef OCTARINE_SHIPPED
  (void)ctx;
  return false;
#else
  auto* registry = ctx.GetRegistry();
  const auto* config = registry != nullptr ? registry->TryGet<GameConfig>() : nullptr;
  return config != nullptr && config->GetEngineOptions().hotReloadEnabled;
#endif
}

void TrackHotReloadScript(LuaBindingContext& ctx, const std::string& absPath) {
#ifdef OCTARINE_SHIPPED
  (void)ctx;
  (void)absPath;
#else
  if (absPath.empty()) return;
  if (auto* tracker = EnsureHotReloadTracker(ctx)) {
    tracker->watcher.Track(absPath);
  }
#endif
}

void UntrackHotReloadScript(LuaBindingContext& ctx, const std::string& absPath) {
#ifdef OCTARINE_SHIPPED
  (void)ctx;
  (void)absPath;
#else
  if (absPath.empty()) return;
  if (auto* tracker = EnsureHotReloadTracker(ctx)) {
    tracker->watcher.Untrack(absPath);
  }
#endif
}

std::size_t GetTrackedHotReloadCount(LuaBindingContext& ctx) {
#ifdef OCTARINE_SHIPPED
  (void)ctx;
  return 0;
#else
  if (const auto* tracker = EnsureHotReloadTracker(ctx)) {
    return tracker->watcher.TrackedCount();
  }
  return 0;
#endif
}

void BindHotReload(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(lua, "set_hot_reload_enabled",
                                 [&ctx](const bool enabled) -> bool { return SetHotReloadEnabled(ctx, enabled); });
  LuaSchemaRegistry::SetFunction(lua, "is_hot_reload_enabled", [&ctx]() -> bool { return IsHotReloadEnabled(ctx); });

  sol::table hotReloadTable = lua.create_named_table("hot_reload");
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "track_script",
                                 [&ctx](const std::string& absPath) { TrackHotReloadScript(ctx, absPath); });
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "untrack_script",
                                 [&ctx](const std::string& absPath) { UntrackHotReloadScript(ctx, absPath); });
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "get_tracked_count",
                                 [&ctx]() -> std::size_t { return GetTrackedHotReloadCount(ctx); });
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "poll_scripts",
                                 [&ctx](sol::this_state s, const sol::optional<double> dtOpt) -> sol::table {
#ifdef OCTARINE_SHIPPED
                                   (void)ctx;
                                   (void)dtOpt;
                                   return sol::state_view(s).create_table();
#else
                                   return PollTrackedScripts(s, ctx, dtOpt);
#endif
                                 });
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "set_on_reload", [&ctx](const sol::object& fnObj) {
#ifdef OCTARINE_SHIPPED
    (void)ctx;
    (void)fnObj;
#else
    SetHotReloadOnReload(ctx, fnObj);
#endif
  });
  LuaSchemaRegistry::SetFunction(hotReloadTable, "hot_reload", "reload_module",
                                 [&ctx](sol::this_state s, const std::string& absPath) -> bool {
#ifdef OCTARINE_SHIPPED
                                   (void)s;
                                   (void)ctx;
                                   (void)absPath;
                                   return false;
#else
                                   return ReloadTrackedModule(s, ctx, absPath);
#endif
                                 });
}

std::string EscapeJsonText(std::string_view input) {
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

std::string SerializeLuaValueToJson(const sol::object& val, std::size_t depth);

bool TryCollectLuaArray(const sol::table& tbl, std::vector<sol::object>& outItems) {
  std::size_t count = 0;
  for (const auto& kv : tbl) {
    if (kv.first.get_type() != sol::type::number) {
      return false;
    }
    const double idx = kv.first.as<double>();
    if (idx < 1.0 || std::floor(idx) != idx) {
      return false;
    }
    ++count;
  }
  if (count == 0U) {
    return false;
  }
  outItems.reserve(count);
  for (std::size_t i = 1; i <= count; ++i) {
    const sol::object elem = tbl.get<sol::object>(i);
    if (!elem.valid() || elem.get_type() == sol::type::lua_nil) {
      outItems.clear();
      return false;
    }
    outItems.push_back(elem);
  }
  return true;
}

// NOLINTNEXTLINE(misc-no-recursion)
std::string SerializeLuaTableToJson(const sol::table& tbl, const std::size_t depth) {
  std::vector<sol::object> arrayItems;
  if (TryCollectLuaArray(tbl, arrayItems)) {
    std::string out = "[";
    for (std::size_t i = 0; i < arrayItems.size(); ++i) {
      if (i > 0U) out.append(", ");
      out.append(SerializeLuaValueToJson(arrayItems[i], depth + 1U));
    }
    out.push_back(']');
    return out;
  }
  std::vector<std::pair<std::string, sol::object>> entries;
  for (const auto& kv : tbl) {
    if (kv.first.get_type() == sol::type::string) {
      entries.emplace_back(kv.first.as<std::string>(), kv.second);
    }
  }
  std::ranges::sort(entries, [](const auto& a, const auto& b) { return a.first < b.first; });
  std::string out = "{";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i > 0U) out.append(", ");
    out.push_back('"');
    out.append(EscapeJsonText(entries[i].first));
    out.append("\": ");
    out.append(SerializeLuaValueToJson(entries[i].second, depth + 1U));
  }
  out.push_back('}');
  return out;
}

// NOLINTNEXTLINE(misc-no-recursion)
std::string SerializeLuaValueToJson(const sol::object& val, const std::size_t depth) {
  if (!val.valid() || val.get_type() == sol::type::lua_nil) {
    return "null";
  }
  switch (val.get_type()) {
    case sol::type::boolean:
      return val.as<bool>() ? "true" : "false";
    case sol::type::number: {
      const double d = val.as<double>();
      if (!std::isfinite(d)) {
        return "null";
      }
      std::ostringstream os;
      os << d;
      return os.str();
    }
    case sol::type::string:
      return "\"" + EscapeJsonText(val.as<std::string>()) + "\"";
    case sol::type::table:
      return depth < 3U ? SerializeLuaTableToJson(val.as<sol::table>(), depth) : "null";
    default:
      return "null";
  }
}

std::string ExtractMetadataJson(const sol::object& metadataObj) {
  if (!metadataObj.valid() || metadataObj.get_type() == sol::type::lua_nil) {
    return {};
  }
  if (metadataObj.get_type() == sol::type::string) {
    return metadataObj.as<std::string>();
  }
  if (metadataObj.get_type() == sol::type::table) {
    return SerializeLuaValueToJson(metadataObj, 0U);
  }
  return {};
}

sol::table MakeDiagnosticResultTable(sol::state_view sv, const bool ok, const std::string& path,
                                     const std::string& error, const bool pending = false) {
  sol::table tbl = sv.create_table();
  tbl["ok"] = ok;
  tbl["path"] = path;
  tbl["error"] = error;
  if (pending) {
    tbl["pending"] = true;
  }
  return tbl;
}

void InvokeDiagnosticCallback(const sol::protected_function& cb, const sol::table& resultTbl) {
  if (!cb.valid()) {
    return;
  }
  const sol::protected_function_result callRes = cb(resultTbl);
  if (!callRes.valid()) {
    const sol::error err = callRes;
    Logger::ErrorLua(std::string("diagnostic callback error: ") + err.what());
  }
}

std::string MakeCompactTimestamp() {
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

std::string MakeUniqueScreenshotSuffix() {
  static std::atomic<std::uint64_t> g_shotSeq{0U};
  const std::uint64_t seq = g_shotSeq.fetch_add(1U, std::memory_order_relaxed) + 1U;
  return MakeCompactTimestamp() + "_" + std::to_string(seq);
}

octarine::DiagnosticRuntimeInfo BuildDiagnosticRuntimeInfo(LuaBindingContext& ctx) {
  std::string gameTitle;
  int windowW = 0;
  int windowH = 0;
  if (auto* registry = ctx.GetRegistry()) {
    if (const auto* config = registry->TryGet<GameConfig>()) {
      if (config->HasLoadedConfig()) {
        gameTitle = config->GetGameTitle();
      }
      windowW = config->windowWidth;
      windowH = config->windowHeight;
    }
  }
  return octarine::CollectDiagnosticRuntimeInfo(TryGetRenderer(ctx), gameTitle, IsHeadlessMode(ctx), windowW, windowH);
}

sol::protected_function ExtractOptionalCallback(const sol::object& cbObj) {
  if (cbObj.valid() && cbObj.is<sol::protected_function>()) {
    return cbObj.as<sol::protected_function>();
  }
  return {};
}

sol::table ExportDiagnosticBundleLua(sol::this_state ts, LuaBindingContext& ctx, const sol::object& metadataObj,
                                     const sol::object& callbackObj) {
  sol::state_view sv(ts);
  const sol::protected_function cb = ExtractOptionalCallback(callbackObj);
  const std::string saveDataPath = ctx.GetSaveDataPath();
  if (saveDataPath.empty()) {
    sol::table errTbl = MakeDiagnosticResultTable(sv, false, "", "Save data path is unavailable");
    InvokeDiagnosticCallback(cb, errTbl);
    return errTbl;
  }

  const std::string metadataJson = ExtractMetadataJson(metadataObj);
  const octarine::DiagnosticRuntimeInfo runtimeInfo = BuildDiagnosticRuntimeInfo(ctx);
  auto* registry = ctx.GetRegistry();
  auto* requester = (registry != nullptr) ? registry->TryGet<octarine::SafeScreenshotRequester>() : nullptr;
  const bool canDeferScreenshot = cb.valid() && !IsHeadlessMode(ctx) && TryGetRenderer(ctx) != nullptr &&
                                  requester != nullptr && requester->request;

  if (canDeferScreenshot) {
    const std::string relShotPath = "diagnostics/_bundle_shot_" + MakeUniqueScreenshotSuffix() + ".png";
    auto syncRes = std::make_shared<std::optional<octarine::DiagnosticBundleResult>>();
    const bool queued = requester->request(
        saveDataPath, relShotPath,
        [cb = cb, saveDataPath = saveDataPath, metadataJson = metadataJson, runtimeInfo = runtimeInfo,
         syncRes = syncRes](const bool shotOk, const std::string& shotPath) {
          octarine::DiagnosticBundleOptions opts{};
          opts.saveDataPath = saveDataPath;
          opts.screenshotPath = shotOk ? shotPath : std::string{};
          opts.deleteScreenshotAfterBundle = shotOk;
          opts.gameMetadataJson = metadataJson;
          opts.runtimeInfo = runtimeInfo;
          const octarine::DiagnosticBundleResult res = octarine::BuildDiagnosticBundle(opts);
          *syncRes = res;
          sol::state_view cbSv(cb.lua_state());
          InvokeDiagnosticCallback(cb, MakeDiagnosticResultTable(cbSv, res.ok, res.bundlePath, res.error));
        });
    if (queued) {
      return MakeDiagnosticResultTable(sv, true, "", "", true);
    }
    if (const auto& syncResult = *syncRes; syncResult.has_value()) {
      const auto& result = *syncResult;
      return MakeDiagnosticResultTable(sv, result.ok, result.bundlePath, result.error);
    }
  }

  octarine::DiagnosticBundleOptions opts{};
  opts.saveDataPath = saveDataPath;
  opts.gameMetadataJson = metadataJson;
  opts.runtimeInfo = runtimeInfo;
  const octarine::DiagnosticBundleResult res = octarine::BuildDiagnosticBundle(opts);
  sol::table tbl = MakeDiagnosticResultTable(sv, res.ok, res.bundlePath, res.error);
  InvokeDiagnosticCallback(cb, tbl);
  return tbl;
}

sol::table CaptureScreenshotLua(sol::this_state ts, LuaBindingContext& ctx, const sol::object& callbackObj) {
  sol::state_view sv(ts);
  const sol::protected_function cb = ExtractOptionalCallback(callbackObj);
  const std::string saveDataPath = ctx.GetSaveDataPath();
  auto* registry = ctx.GetRegistry();
  auto* requester = (registry != nullptr) ? registry->TryGet<octarine::SafeScreenshotRequester>() : nullptr;
  if (saveDataPath.empty() || IsHeadlessMode(ctx) || TryGetRenderer(ctx) == nullptr || requester == nullptr ||
      !requester->request) {
    sol::table errTbl = MakeDiagnosticResultTable(sv, false, "", "Screenshot capture is unavailable");
    InvokeDiagnosticCallback(cb, errTbl);
    return errTbl;
  }

  const std::string relPath = "screenshots/screenshot_" + MakeUniqueScreenshotSuffix() + ".png";
  auto syncState = std::make_shared<std::optional<std::pair<bool, std::string>>>();
  const bool queued = requester->request(saveDataPath, relPath, [cb, syncState](const bool ok, const std::string& p) {
    *syncState = std::make_pair(ok, p);
    if (cb.valid()) {
      sol::state_view cbSv(cb.lua_state());
      InvokeDiagnosticCallback(
          cb, MakeDiagnosticResultTable(cbSv, ok, p, ok ? std::string{} : std::string("Screenshot capture failed")));
    }
  });
  if (queued) {
    return MakeDiagnosticResultTable(sv, true, "", "", true);
  }
  if (const auto& syncCapture = *syncState; syncCapture.has_value()) {
    const auto& [ok, path] = *syncCapture;
    return MakeDiagnosticResultTable(sv, ok, path, ok ? "" : "Screenshot capture failed");
  }
  return MakeDiagnosticResultTable(sv, false, "", "Screenshot capture failed");
}

void BindDiagnosticBundle(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      lua, "export_diagnostic_bundle",
      [&ctx](sol::this_state ts, const sol::object& metadataObj, const sol::object& callbackObj) -> sol::table {
        return ExportDiagnosticBundleLua(ts, ctx, metadataObj, callbackObj);
      });
  LuaSchemaRegistry::SetFunction(lua, "capture_screenshot",
                                 [&ctx](sol::this_state ts, const sol::object& callbackObj) -> sol::table {
                                   return CaptureScreenshotLua(ts, ctx, callbackObj);
                                 });
}
void BindPerfProfiling(sol::state& lua) {
  LuaSchemaRegistry::SetFunction(
      lua, "get_monotonic_ns", []() -> std::int64_t { return static_cast<std::int64_t>(octarine::NowMonotonicNs()); });

  // Register schemas for LuaProfiler intrinsics while binding directly to avoid polluting
  // sol2 transition counters with profiler scope push/pop calls.
#ifndef OCTARINE_SHIPPED
  LuaSchemaRegistry::RegisterFunctionSchema(
      "perf_scope_begin", octarine::lua_schema::LuaFunctionSchema{
                              .params = {{.name = "name", .type = "string", .optional = false, .variadic = false}},
                          });
  LuaSchemaRegistry::RegisterFunctionSchema(
      "perf_scope_end", octarine::lua_schema::LuaFunctionSchema{
                            .params = {{.name = "name", .type = "string", .optional = true, .variadic = false}},
                        });
  LuaSchemaRegistry::RegisterFunctionSchema("perf_lua_dump_summary",
                                            octarine::lua_schema::LuaFunctionSchema{.returns = {"string"}});
  LuaSchemaRegistry::RegisterFunctionSchema("perf_lua_is_active",
                                            octarine::lua_schema::LuaFunctionSchema{.returns = {"boolean"}});
#endif

#ifdef OCTARINE_PROFILING
  lua.set_function("perf_scope_begin", [](const std::string_view name) {
    if (octarine::LuaProfiler::IsActive()) {
      octarine::LuaProfiler::Instance().BeginScope(name);
    }
  });
  lua.set_function("perf_scope_end", [](const sol::optional<std::string_view>& name) {
    if (octarine::LuaProfiler::IsActive()) {
      octarine::LuaProfiler::Instance().EndScope(name.value_or(std::string_view{}));
    }
  });
  lua.set_function("perf_lua_dump_summary", []() -> std::string {
    auto& profiler = octarine::LuaProfiler::Instance();
    if (!octarine::LuaProfiler::IsActive() && !profiler.HasRecordedData()) {
      return {};
    }
    const std::string summary = profiler.FormatSummary();
    if (!summary.empty()) {
      Logger::Info(summary);
    }
    return summary;
  });
  lua.set_function("perf_lua_is_active", []() -> bool { return octarine::LuaProfiler::IsActive(); });
#else
  lua.set_function("perf_scope_begin", [](const std::string_view /*name*/) {});
  lua.set_function("perf_scope_end", [](const sol::optional<std::string_view>& /*name*/) {});
  lua.set_function("perf_lua_dump_summary", []() -> std::string { return {}; });
  lua.set_function("perf_lua_is_active", []() -> bool { return false; });
#endif
}
}  // namespace

void LuaModuleBinding<GameModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  BindDiagnostics(lua, ctx);
  BindPerfProfiling(lua);
  BindDiagnosticBundle(lua, ctx);
  BindSubsteppingAndDt(lua, ctx);
  BindExecutionEnvironment(lua, ctx);
  BindStateInspection(lua, ctx);
  BindWorldAndCamera(lua, ctx);
  BindUserSettings(lua, ctx);
  BindWindowAndDisplay(lua, ctx);
  BindCursorApi(lua, ctx);
  BindAudioSettings(lua, ctx);
  BindPlatformAndBuild(lua, ctx);
  BindHotReload(lua, ctx);
}
