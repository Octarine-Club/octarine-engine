#include "Engine/FrameLoop.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_atomic.h>
#include <SDL3_mixer/SDL_mixer.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>

#include "AssetManager/AssetHotReload.h"
#include "AssetManager/AssetManager.h"
#include "Audio/AudioTrackCache.h"
#include "Components/UITextInputComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "Engine/EngineRuntime.h"
#include "Engine/GameModuleHooks.h"
#include "Engine/ShaderHotReload.h"
#include "EventBus/EventBus.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "Events/TextInputEvent.h"
#include "Events/WindowLifecycleEvent.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "Game/UserSettings.h"
#include "General/DiagnosticBundle.h"
#include "General/FileSandbox.h"
#include "General/FrameAllocTracker.h"
#include "General/Logger.h"
#ifdef OCTARINE_PROFILING
#include "General/LuaProfiler.h"
#endif
#include "General/PerfUtils.h"
#include "General/Utf8Path.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/RenderQueueStats.h"
#include "Renderer/Renderer.h"
#include "Systems/AudioSystem.h"
#include "Systems/DrawColliderSystem.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"
#include "Systems/KDTreeCollisionSystem.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/RenderTextSystem.h"
#include "Systems/TilemapSystem.h"
#include "Systems/UIButtonSystem.h"
#include "UI/UIRuntime.h"

#ifndef OCTARINE_SHIPPED
#include "Dev/DevListenServer.h"
#include "UI/UIPreviewer.h"
#endif

#ifdef OCTARINE_WITH_IMGUI
#include "Debug/DebugMenuRegistry.h"
#include "Debug/DebugShortcut.h"
#ifndef OCTARINE_SHIPPED
#include "Debug/Panels/DebugParticleInspectorPanel.h"
#endif
#include "Engine/SceneLoader.h"
#include "Systems/RenderDebugGUISystem.h"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#endif

namespace {
// Portable env read. MSVC deprecates std::getenv (C4996) and the build treats warnings as errors,
// so use _dupenv_s there - mirrors the split in Lua/LuaApiManifest.cpp. Returns "" when unset.
std::string GetEnvVar(const char* name) {
#ifdef _MSC_VER
  char* value = nullptr;
  size_t len = 0;
  const bool ok = _dupenv_s(&value, &len, name) == 0 && value != nullptr;
  const std::string result = ok ? std::string(value) : std::string();
  free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
#endif
}

PresentationMode ResolveFramingModeForPreview(const GameConfig& config, [[maybe_unused]] Registry* registry) {
#ifndef OCTARINE_SHIPPED
  if (registry != nullptr) {
    if (const auto* previewer = registry->TryGet<UIPreviewer>();
        previewer != nullptr && previewer->HasSimulatedViewport()) {
      return previewer->IntegerZoomSimulation() ? PresentationMode::IntegerScale : PresentationMode::Letterbox;
    }
  }
#endif
  return config.GetEngineOptions().presentationMode;
}

void SyncLuaWindowGlobals(sol::state* lua, const int w, const int h) {
  if (lua == nullptr) return;
  (*lua)["game_window_width"] = w;
  (*lua)["game_window_height"] = h;
}

bool TryApplySimulatedViewport([[maybe_unused]] Registry* registry, [[maybe_unused]] GameConfig& gameConfig,
                               [[maybe_unused]] int& simW, [[maybe_unused]] int& simH) {
#ifndef OCTARINE_SHIPPED
  if (registry == nullptr) {
    return false;
  }
  const auto* previewer = registry->TryGet<UIPreviewer>();
  if (previewer == nullptr || !previewer->HasSimulatedViewport()) {
    return false;
  }
  simW = previewer->SimulatedWidth();
  simH = previewer->SimulatedHeight();
  gameConfig.windowWidth = simW;
  gameConfig.windowHeight = simH;
  return true;
#else
  return false;
#endif
}

void SyncLogicalSceneSize(Renderer& renderer, GameConfig& gameConfig, sol::state* lua, const int logicalW,
                          const int logicalH) {
  if (logicalW == gameConfig.windowWidth && logicalH == gameConfig.windowHeight &&
      renderer.GetLogicalWidth() == logicalW && renderer.GetLogicalHeight() == logicalH) {
    return;
  }
  gameConfig.windowWidth = logicalW;
  gameConfig.windowHeight = logicalH;
  renderer.SetLogicalSize(logicalW, logicalH);
  SyncLuaWindowGlobals(lua, logicalW, logicalH);
}

bool ResolveOutputPixelSize(SDL_Renderer* sdlRenderer, const int offscreenW, const int offscreenH, int& outPixelW,
                            int& outPixelH) {
  if (offscreenW > 0 && offscreenH > 0) {
    outPixelW = offscreenW;
    outPixelH = offscreenH;
    return true;
  }
  return SDL_GetRenderOutputSize(sdlRenderer, &outPixelW, &outPixelH) && outPixelW > 0 && outPixelH > 0;
}

std::optional<SDL_FRect> PrepareSceneTargetForWindow(Renderer& renderer, SDL_Renderer* sdlRenderer,
                                                     GameConfig& gameConfig, sol::state* lua,
                                                     [[maybe_unused]] Registry* registry,
                                                     const bool isHeadlessOrCapture, const int offscreenW = 0,
                                                     const int offscreenH = 0) {
  if (sdlRenderer == nullptr) return std::nullopt;
  int simW = 0;
  int simH = 0;
  const bool hasSimViewport = TryApplySimulatedViewport(registry, gameConfig, simW, simH);

  if (isHeadlessOrCapture) {
    const int targetW = std::max(1, gameConfig.windowWidth);
    const int targetH = std::max(1, gameConfig.windowHeight);
    if (renderer.GetLogicalWidth() != targetW || renderer.GetLogicalHeight() != targetH) {
      renderer.SetLogicalSize(targetW, targetH);
      SyncLuaWindowGlobals(lua, targetW, targetH);
    }
    renderer.EnsureSceneTargetSize(sdlRenderer, targetW, targetH);
    return std::nullopt;
  }
  int outPixelW = 0;
  int outPixelH = 0;
  if (!ResolveOutputPixelSize(sdlRenderer, offscreenW, offscreenH, outPixelW, outPixelH)) {
    return std::nullopt;
  }

  const auto& opts = gameConfig.GetEngineOptions();
  const auto [logicalW, logicalH] =
      hasSimViewport ? std::pair<int, int>{simW, simH}
                     : Renderer::ComputeLogicalSceneSize(
                           gameConfig.GetBaseWidth(), gameConfig.GetBaseHeight(), outPixelW, outPixelH,
                           opts.presentationMode, gameConfig.GetMinAspectRatio(), gameConfig.GetMaxAspectRatio());
  SyncLogicalSceneSize(renderer, gameConfig, lua, logicalW, logicalH);

  const PresentationMode framingMode = ResolveFramingModeForPreview(gameConfig, registry);
  const SDL_FRect compositeRect = Renderer::ComputeCompositeRect(gameConfig.windowWidth, gameConfig.windowHeight,
                                                                 outPixelW, outPixelH, framingMode);
  const auto [targetW, targetH] =
      Renderer::ComputeSceneTargetSize(gameConfig.windowWidth, gameConfig.windowHeight, compositeRect, framingMode);
  renderer.EnsureSceneTargetSize(sdlRenderer, targetW, targetH);
  return SDL_FRect{std::round(compositeRect.x), std::round(compositeRect.y),
                   std::max(1.0F, std::round(compositeRect.w)), std::max(1.0F, std::round(compositeRect.h))};
}

void SyncViewportRectFromWindow(SDL_Window* window, SDL_Renderer* sdlRenderer, const GameConfig& config,
                                Registry* registry, ViewportInfo& viewportInfo, const int offscreenW = 0,
                                const int offscreenH = 0) {
  if (window == nullptr) {
    if (offscreenW > 0 && offscreenH > 0) {
      const PresentationMode framingMode = ResolveFramingModeForPreview(config, registry);
      const SDL_FRect rect =
          Renderer::ComputeCompositeRect(config.windowWidth, config.windowHeight, offscreenW, offscreenH, framingMode);
      viewportInfo.x = rect.x;
      viewportInfo.y = rect.y;
      viewportInfo.width = rect.w;
      viewportInfo.height = rect.h;
    }
    return;
  }
  int windowW = 0;
  int windowH = 0;
  SDL_GetWindowSize(window, &windowW, &windowH);
  const PresentationMode framingMode = ResolveFramingModeForPreview(config, registry);
  int outPixelW = 0;
  int outPixelH = 0;
  if (sdlRenderer != nullptr && SDL_GetRenderOutputSize(sdlRenderer, &outPixelW, &outPixelH) && outPixelW > 0 &&
      outPixelH > 0 && windowW > 0 && windowH > 0) {
    const SDL_FRect physRect =
        Renderer::ComputeCompositeRect(config.windowWidth, config.windowHeight, outPixelW, outPixelH, framingMode);
    const float sx = static_cast<float>(windowW) / static_cast<float>(outPixelW);
    const float sy = static_cast<float>(windowH) / static_cast<float>(outPixelH);
    viewportInfo.x = physRect.x * sx;
    viewportInfo.y = physRect.y * sy;
    viewportInfo.width = physRect.w * sx;
    viewportInfo.height = physRect.h * sy;
    return;
  }
  const SDL_FRect rect =
      Renderer::ComputeCompositeRect(config.windowWidth, config.windowHeight, windowW, windowH, framingMode);
  viewportInfo.x = rect.x;
  viewportInfo.y = rect.y;
  viewportInfo.width = rect.w;
  viewportInfo.height = rect.h;
}

void CaptureWindowStateOnEvent(octarine::UserSettings& userSettings, SDL_Window* window, const Uint32 eventType) {
  if (eventType == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || eventType == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
    userSettings.CaptureWindow(window);
    return;
  }
  const auto savedMode = userSettings.windowMode;
  const bool savedFullscreen = userSettings.fullscreen;
  const int savedW = userSettings.windowWidth;
  const int savedH = userSettings.windowHeight;
  const int savedX = userSettings.windowX;
  const int savedY = userSettings.windowY;
  const bool savedHasPlacement = userSettings.hasWindowPlacement;
  userSettings.CaptureWindow(window);
  const bool wasNonWindowed = savedFullscreen || (savedMode.has_value() && *savedMode != WindowMode::Windowed);
  if (wasNonWindowed) {
    userSettings.windowWidth = savedW;
    userSettings.windowHeight = savedH;
    userSettings.windowX = savedX;
    userSettings.windowY = savedY;
    userSettings.hasWindowPlacement = savedHasPlacement;
  }
  if (savedMode.has_value()) {
    userSettings.SetWindowMode(*savedMode);
  } else {
    userSettings.fullscreen = savedFullscreen;
  }
}

bool IsResizeOrDisplayEvent(const Uint32 eventType) {
  return eventType == SDL_EVENT_WINDOW_RESIZED || eventType == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
         eventType == SDL_EVENT_WINDOW_DISPLAY_CHANGED;
}
}  // namespace

FrameLoop::FrameLoop(Game* game, Registry* registry, EventBus* eventBus, Renderer* renderer, EngineRuntime* runtime,
                     sol::state& lua)
    : game_(game), registry_(registry), event_bus_(eventBus), renderer_(renderer), runtime_(runtime), lua_(lua) {
  if (registry_ != nullptr) {
    last_clear_generation_ = registry_->ClearUserEntitiesGeneration();
    if (registry_->TryGet<FrameTimingState>() == nullptr) {
      registry_->Set<FrameTimingState>(FrameTimingState{});
    }
    registry_->Set<octarine::SafeScreenshotRequester>(
        octarine::SafeScreenshotRequester{[this](const std::string& saveDataPath, const std::string& relativeSubpath,
                                                 octarine::SafeScreenshotRequester::Callback onComplete) {
          return RequestSafeScreenshot(saveDataPath, relativeSubpath, std::move(onComplete));
        }});
  }
  if (const std::string path = GetEnvVar("OCTARINE_CAPTURE_PATH"); !path.empty()) {
    capture_path_ = path;
    if (const std::string frame = GetEnvVar("OCTARINE_CAPTURE_FRAME"); !frame.empty()) {
      capture_frame_ = std::stol(frame);
    }
  }
}

FrameLoop::~FrameLoop() {
  pending_safe_screenshots_.clear();
  completed_safe_screenshots_.clear();
  if (registry_ != nullptr) {
    if (auto* hook = registry_->TryGet<octarine::SafeScreenshotRequester>()) {
      hook->request = nullptr;
    }
  }
}

namespace {

bool HasValidSafePathSegments(std::string_view normalized) {
  std::size_t pos = 0;
  while (pos <= normalized.size()) {
    const std::size_t slash = normalized.find('/', pos);
    const std::string_view segment =
        (slash == std::string_view::npos) ? normalized.substr(pos) : normalized.substr(pos, slash - pos);
    if (segment.empty() || segment == "." || segment == "..") {
      return false;
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1U;
  }
  return true;
}

bool ValidateSafeScreenshotSubpath(const std::string& relativeSubpath, std::string& outNormalized,
                                   std::string& outFirstDir) {
  if (relativeSubpath.empty() || relativeSubpath.find('\0') != std::string::npos ||
      relativeSubpath.find(':') != std::string::npos) {
    return false;
  }

  outNormalized = relativeSubpath;
  std::ranges::replace(outNormalized, '\\', '/');
  if (outNormalized.front() == '/' || outNormalized.back() == '/') {
    return false;
  }

  const std::size_t firstSlash = outNormalized.find('/');
  if (firstSlash == std::string::npos || firstSlash + 1U >= outNormalized.size()) {
    return false;
  }
  outFirstDir = outNormalized.substr(0, firstSlash);
  if (outFirstDir != "diagnostics" && outFirstDir != "screenshots") {
    return false;
  }
  return HasValidSafePathSegments(outNormalized);
}

bool CaptureSafeScreenshotToPath(Renderer* renderer, EngineRuntime* runtime, const std::string& fullPath) {
  if (renderer == nullptr || runtime == nullptr || runtime->SdlRenderer() == nullptr) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path target = octarine::Utf8Path(fullPath);
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
  }
  return !ec && renderer->CaptureScene(runtime->SdlRenderer(), fullPath);
}

}  // namespace

std::string FrameLoop::ResolveSafeScreenshotPath(const std::string& saveDataPath, const std::string& relativeSubpath) {
  std::string normalized;
  std::string firstDir;
  if (saveDataPath.empty() || !ValidateSafeScreenshotSubpath(relativeSubpath, normalized, firstDir)) {
    return {};
  }

  std::string resolved = file_sandbox::Resolve(saveDataPath, normalized);
  if (resolved.empty()) {
    return {};
  }

  std::error_code ec;
  const std::filesystem::path basePath = octarine::Utf8Path(saveDataPath);
  const std::filesystem::path targetPath = octarine::Utf8Path(resolved);
  const auto targetStatus = std::filesystem::symlink_status(targetPath, ec);
  if (!ec && std::filesystem::is_symlink(targetStatus)) {
    return {};
  }

  const std::filesystem::path canonBase = std::filesystem::weakly_canonical(basePath, ec);
  const std::filesystem::path canonTarget =
      ec ? std::filesystem::path{} : std::filesystem::weakly_canonical(targetPath, ec);
  if (ec) {
    return {};
  }
  const std::filesystem::path rel = canonTarget.lexically_relative(canonBase);
  if (rel.empty() || *rel.begin() == ".." || octarine::PathToUtf8(*rel.begin()) != firstDir) {
    return {};
  }
  return resolved;
}

bool FrameLoop::RequestSafeScreenshot(const std::string& saveDataPath, const std::string& relativeSubpath,
                                      SafeScreenshotCallback onComplete) {
  const std::string resolved = ResolveSafeScreenshotPath(saveDataPath, relativeSubpath);
  const bool canCapture = !resolved.empty() && !IsHeadlessRuntime() && renderer_ != nullptr && runtime_ != nullptr &&
                          runtime_->SdlRenderer() != nullptr;
  if (!canCapture) {
    if (onComplete) {
      onComplete(false, "");
    }
    return false;
  }
  pending_safe_screenshots_.push_back(PendingSafeScreenshot{resolved, std::move(onComplete)});
  return true;
}

void FrameLoop::CapturePendingSafeScreenshots(const bool captureAvailable) {
  if (pending_safe_screenshots_.empty()) {
    return;
  }
  auto requests = std::move(pending_safe_screenshots_);
  pending_safe_screenshots_.clear();

  for (auto& req : requests) {
    const bool ok = captureAvailable && CaptureSafeScreenshotToPath(renderer_, runtime_, req.fullPath);
    completed_safe_screenshots_.push_back(
        CompletedSafeScreenshot{ok, ok ? std::move(req.fullPath) : std::string{}, std::move(req.onComplete)});
  }
}

void FrameLoop::DispatchCompletedSafeScreenshots() {
  if (completed_safe_screenshots_.empty()) {
    return;
  }
  auto completed = std::move(completed_safe_screenshots_);
  completed_safe_screenshots_.clear();

  for (auto& item : completed) {
    if (item.onComplete) {
      item.onComplete(item.ok, item.fullPath);
    }
  }
}

void FrameLoop::SyncSceneTargetAndScale(GameConfig& config) {
  if (renderer_ == nullptr || runtime_ == nullptr) {
    return;
  }
#ifndef OCTARINE_SHIPPED
  const auto* previewer = registry_ != nullptr ? registry_->TryGet<UIPreviewer>() : nullptr;
  const bool pendingCap = (previewer != nullptr && previewer->HasPendingCapture());
#else
  constexpr bool pendingCap = false;
#endif
  const bool isHeadlessOrCapture =
      !runtime_->IsGpuOffscreen() && (IsHeadlessRuntime() || !capture_path_.empty() || pendingCap);
  PrepareSceneTargetForWindow(*renderer_, runtime_->SdlRenderer(), config, &lua_, registry_, isHeadlessOrCapture,
                              runtime_->OffscreenWidth(), runtime_->OffscreenHeight());
  if (auto* ctx = registry_->TryGet<EngineContext>()) {
    ctx->sceneRenderScale = renderer_->GetRenderScale();
    ctx->sceneRenderScaleX = renderer_->GetRenderScaleX();
    ctx->sceneRenderScaleY = renderer_->GetRenderScaleY();
  }
}

void FrameLoop::Begin() {
  nanoseconds_previous_frame_ = SDL_GetTicksNS();
  ResetAccumulator();
  if (registry_ != nullptr) {
    last_clear_generation_ = registry_->ClearUserEntitiesGeneration();
  }
  if (auto* gameConfig = registry_->TryGet<GameConfig>()) {
    SyncSceneTargetAndScale(*gameConfig);
    if (auto* viewportInfo = registry_->TryGet<ViewportInfo>()) {
      SyncViewportRectFromWindow(runtime_->Window(), runtime_->SdlRenderer(), *gameConfig, registry_, *viewportInfo,
                                 runtime_->OffscreenWidth(), runtime_->OffscreenHeight());
    }
  }
  int count = 0;
  if (SDL_JoystickID* gamepads = SDL_GetGamepads(&count)) {
    auto* inputSys = registry_->TryGet<InputSystem>();
    for (int i = 0; i < count; ++i) {
      SDL_Gamepad* pad = SDL_OpenGamepad(gamepads[i]);
      if (inputSys != nullptr) {
        inputSys->OnGamepadAdded(gamepads[i], pad);
      }
    }
    SDL_free(gamepads);
  }
#ifdef OCTARINE_ALLOC_TRACKING
  octarine::FrameAllocTracker::ConfigureFromEnv();
  octarine::FrameAllocTracker::InstallLuaHook(lua_.lua_state());
#endif
}

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
bool FrameLoop::MatchesDebugToggleKey(const SDL_KeyboardEvent& key, const std::string& keyName) {
  auto& cache = debug_toggle_key_cache_;
  if (!cache.resolved || cache.name != keyName) {
    cache.name = keyName;
    cache.key = SDL_GetKeyFromName(cache.name.c_str());
    cache.scancode = SDL_GetScancodeFromName(cache.name.c_str());
    cache.resolved = true;
    if (cache.key == SDLK_UNKNOWN && cache.scancode == SDL_SCANCODE_UNKNOWN) {
      Logger::Warn("Unrecognized DebugOverlayToggleKey '" + cache.name + "'; debug overlay toggle is disabled.");
    }
  }
  return (cache.key != SDLK_UNKNOWN && key.key == cache.key) ||
         (cache.scancode != SDL_SCANCODE_UNKNOWN && key.scancode == cache.scancode);
}

bool FrameLoop::TryToggleDebugGui(const SDL_KeyboardEvent& key) {
  constexpr auto kChordMods = static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT);
  if (key.repeat || (key.mod & kChordMods) != 0 || game_ == nullptr || registry_ == nullptr) {
    return false;
  }
  if (!game_->IsDevMode() && !game_->IsUiPreviewMode()) {
    return false;
  }
  if (const auto* uiButtons = registry_->TryGet<UIButtonSystem>();
      uiButtons != nullptr && uiButtons->HasActiveTextInput()) {
    return false;
  }
  auto& opts = registry_->Get<GameConfig>().GetEngineOptions();
  // Only suppress on WantTextInput while ImGui is visible; NewFrame() is skipped while hidden,
  // so a stale WantTextInput flag must not block re-opening the overlay.
  if (opts.debugOverlayToggleKey.empty() || (opts.showDebugGUI && ImGui::GetIO().WantTextInput)) {
    return false;
  }
  if (!MatchesDebugToggleKey(key, opts.debugOverlayToggleKey)) {
    return false;
  }
  opts.showDebugGUI = !opts.showDebugGUI;
  if (!opts.showDebugGUI) {
    game_->ReturnFocusToGame();
  }
  return true;
}

namespace {
bool DispatchPanelShortcut(const SDL_KeyboardEvent& key, EngineOptions& opts,
                           octarine::debug::DebugMenuRegistry& debugReg) {
  for (auto& panel : debugReg.Panels()) {
    if (!panel.parsedShortcut.valid) continue;
    if (!octarine::debug::MatchesDebugShortcut(key, panel.parsedShortcut)) continue;
    if (!opts.showDebugGUI) {
      opts.showDebugGUI = true;
      panel.isOpen = true;
    } else {
      panel.isOpen = !panel.isOpen;
    }
    return true;
  }
  return false;
}

bool DispatchToggleShortcut(const SDL_KeyboardEvent& key, octarine::debug::DebugMenuRegistry& debugReg) {
  return std::ranges::any_of(debugReg.Toggles(), [&](const auto& toggle) {
    if (!toggle.parsedShortcut.valid || !toggle.getter || !toggle.setter ||
        !octarine::debug::MatchesDebugShortcut(key, toggle.parsedShortcut)) {
      return false;
    }
    toggle.setter(!toggle.getter());
    return true;
  });
}

bool DispatchActionShortcut(const SDL_KeyboardEvent& key, Registry& registry,
                            octarine::debug::DebugMenuRegistry& debugReg) {
  return std::ranges::any_of(debugReg.Actions(), [&](const auto& action) {
    if (!action.parsedShortcut.valid || !action.callback ||
        !octarine::debug::MatchesDebugShortcut(key, action.parsedShortcut)) {
      return false;
    }
    action.callback(registry);
    return true;
  });
}

bool DispatchRegisteredDebugShortcut(const SDL_KeyboardEvent& key, Registry& registry, EngineOptions& opts,
                                     octarine::debug::DebugMenuRegistry& debugReg) {
  return DispatchPanelShortcut(key, opts, debugReg) || DispatchToggleShortcut(key, debugReg) ||
         DispatchActionShortcut(key, registry, debugReg);
}
}  // namespace

bool FrameLoop::TryDispatchDebugShortcut(const SDL_KeyboardEvent& key) {
  if (key.repeat || game_ == nullptr || registry_ == nullptr) return false;
  if (!game_->IsDevMode() && !game_->IsUiPreviewMode()) return false;

  auto& opts = registry_->Get<GameConfig>().GetEngineOptions();
  if (opts.showDebugGUI && ImGui::GetIO().WantTextInput) return false;

  RenderDebugGUISystem::EnsureBuiltInsInstalled(*registry_);
  auto* debugReg = registry_->TryGet<octarine::debug::DebugMenuRegistry>();
  if (debugReg == nullptr) return false;

  static const auto kReloadShortcut = octarine::debug::ParseDebugShortcut("Ctrl+R");
  if (octarine::debug::MatchesDebugShortcut(key, kReloadShortcut)) {
    if (auto* loader = registry_->TryGet<SceneLoader*>(); loader != nullptr && *loader != nullptr) {
      (*loader)->ReloadScene();
    }
    return true;
  }

  return DispatchRegisteredDebugShortcut(key, *registry_, opts, *debugReg);
}
#endif

void FrameLoop::ProcessInput() {
  PROFILE_NAMED_SCOPE("Game::ProcessInput");
  SDL_Event event;

  while (SDL_PollEvent(&event)) {
#ifdef OCTARINE_WITH_IMGUI
    ImGui_ImplSDL3_ProcessEvent(&event);
    auto& io = ImGui::GetIO();
    float mouseX = 0.0F, mouseY = 0.0F;
    const unsigned int buttons = SDL_GetMouseState(&mouseX, &mouseY);
    io.MousePos = ImVec2(mouseX, mouseY);
    io.MouseDown[0] = buttons & SDL_BUTTON_MASK(SDL_BUTTON_LEFT);
    io.MouseDown[1] = buttons & SDL_BUTTON_MASK(SDL_BUTTON_RIGHT);
#endif

    switch (event.type) {
      case SDL_EVENT_QUIT:
        Game::Quit();
        break;

      case SDL_EVENT_WILL_ENTER_BACKGROUND:
      case SDL_EVENT_TERMINATING: {
        // Mobile OSes (Android/iOS) frequently kill apps while backgrounded without firing
        // SDL_EVENT_QUIT, so flush user settings as soon as the app transitions to background.
        static_cast<void>(game_->SaveUserSettings());
        break;
      }

      case SDL_EVENT_KEY_DOWN:
#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
        if (TryToggleDebugGui(event.key) || TryDispatchDebugShortcut(event.key)) {
          break;
        }
        [[fallthrough]];
#endif
      case SDL_EVENT_KEY_UP:
        DispatchKeyInput(event.key);
        break;
      case SDL_EVENT_TEXT_INPUT:
        DispatchTextInput(event.text);
        break;
      case SDL_EVENT_TEXT_EDITING:
        DispatchTextEditing(event.edit);
        break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP:
        DispatchMouseButtonInput(event.button);
        break;
      case SDL_EVENT_MOUSE_MOTION:
        DispatchMouseMotionInput(event.motion);
        break;
      case SDL_EVENT_MOUSE_WHEEL:
        DispatchMouseWheelInput(event.wheel);
        break;
      case SDL_EVENT_GAMEPAD_ADDED:
      case SDL_EVENT_GAMEPAD_REMOVED:
      case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      case SDL_EVENT_GAMEPAD_BUTTON_UP:
        HandleGamepadEvent(event);
        break;
      case SDL_EVENT_AUDIO_DEVICE_ADDED:
      case SDL_EVENT_AUDIO_DEVICE_REMOVED:
        DispatchAudioDeviceEvent(event.adevice);
        break;
      case SDL_EVENT_WINDOW_MOVED:
      case SDL_EVENT_WINDOW_RESIZED:
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
      case SDL_EVENT_WINDOW_MAXIMIZED:
      case SDL_EVENT_WINDOW_MINIMIZED:
      case SDL_EVENT_WINDOW_RESTORED:
      case SDL_EVENT_WINDOW_FOCUS_LOST:
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
      case SDL_EVENT_WINDOW_OCCLUDED:
      case SDL_EVENT_WINDOW_EXPOSED:
      case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
      case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: {
        HandleWindowEvent(event);
        break;
      }
      default:
        break;
    }
  }
}

namespace {

void HandleGamepadAddedEvent(const SDL_JoystickID id, Registry* registry, InputSystem* inputSys) {
  SDL_Gamepad* pad = SDL_OpenGamepad(id);
  if (inputSys) inputSys->OnGamepadAdded(id, pad);
  if (auto* uiButtons = registry->TryGet<UIButtonSystem>()) uiButtons->OnGamepadConnected();
}

void HandleGamepadRemovedEvent(const SDL_JoystickID id, InputSystem* inputSys) {
  if (inputSys) inputSys->OnGamepadRemoved(id);
  if (SDL_Gamepad* gamepad = SDL_GetGamepadFromID(id)) SDL_CloseGamepad(gamepad);
}

void HandleGamepadAxisMotionEvent(const SDL_GamepadAxisEvent& gaxis, InputSystem* inputSys) {
  if (!inputSys) return;
  const float denom = (gaxis.value < 0) ? 32768.0f : 32767.0f;
  const float norm = static_cast<float>(gaxis.value) / denom;
  if (std::abs(norm) > 0.25f) inputSys->NoteGamepadActivity(gaxis.which);
}

void EnsureParentDirectories(const std::string& filePath) {
  std::error_code ec;
  const auto parent = std::filesystem::path(filePath).parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
  }
}

void MaybeRenderPausedUiPreview([[maybe_unused]] Registry* registry) {
#ifndef OCTARINE_SHIPPED
  if (registry == nullptr) return;
  if (auto* uiPreviewer = registry->TryGet<UIPreviewer>()) {
    uiPreviewer->RenderWhenPaused(*registry);
  }
#endif
}

void MaybeSyncPreviewBackdrop([[maybe_unused]] Registry* registry) {
#ifndef OCTARINE_SHIPPED
  if (registry == nullptr) return;
  if (auto* uiPreviewer = registry->TryGet<UIPreviewer>()) {
    uiPreviewer->SyncActivePreview();
    uiPreviewer->EmitBackdropIfNeeded(*registry);
  }
#endif
}

void WriteOneShotUiAuditJson([[maybe_unused]] Registry* registry, [[maybe_unused]] const std::string& auditJsonPath) {
#ifndef OCTARINE_SHIPPED
  if (auditJsonPath.empty() || registry == nullptr) return;
  const auto* uiPreviewer = registry->TryGet<UIPreviewer>();
  if (uiPreviewer == nullptr) return;
  const std::string json = uiPreviewer->AuditLayoutJson();
  if (auditJsonPath == "-") {
    std::cout << json << std::flush;
    return;
  }
  EnsureParentDirectories(auditJsonPath);
  std::ofstream out(auditJsonPath, std::ios::trunc);
  if (out) {
    out << json;
    Logger::Info("FrameLoop: wrote UI audit JSON to " + auditJsonPath);
  }
#endif
}

std::string ConsumePendingUiPreviewCapture([[maybe_unused]] Registry* registry) {
#ifndef OCTARINE_SHIPPED
  if (registry == nullptr) return {};
  if (auto* uiPreviewer = registry->TryGet<UIPreviewer>()) {
    return uiPreviewer->ConsumePendingCapturePath();
  }
#endif
  return {};
}

void FinishPendingPanelCapture([[maybe_unused]] Renderer* renderer, [[maybe_unused]] SDL_Renderer* sdlRenderer,
                               [[maybe_unused]] Registry* registry, [[maybe_unused]] const std::string& pendingPath) {
#ifndef OCTARINE_SHIPPED
  if (pendingPath.empty() || renderer == nullptr || sdlRenderer == nullptr || registry == nullptr) return;
  if (auto* uiPreviewer = registry->TryGet<UIPreviewer>()) {
    const bool capOk = renderer->CaptureScene(sdlRenderer, pendingPath);
    uiPreviewer->SetLastCaptureStatus(capOk ? ("Saved " + std::filesystem::path(pendingPath).filename().string())
                                            : "Capture failed");
  }
#endif
}

bool ShouldClearBackbuffer(SDL_Renderer* sdlRenderer, const GameConfig& gameConfig,
                           const std::optional<SDL_FRect>& compositeRect) {
  if (!compositeRect.has_value() || gameConfig.GetEngineOptions().showDebugGUI) {
    return true;
  }
  int outPixelW = 0;
  int outPixelH = 0;
  const bool coversOutput = SDL_GetRenderOutputSize(sdlRenderer, &outPixelW, &outPixelH) && compositeRect->x <= 0.0F &&
                            compositeRect->y <= 0.0F &&
                            (compositeRect->x + compositeRect->w) >= static_cast<float>(outPixelW) &&
                            (compositeRect->y + compositeRect->h) >= static_cast<float>(outPixelH);
  return !coversOutput;
}

void CompositeSceneToTarget(Renderer* renderer, SDL_Renderer* sdlRenderer, Registry* registry,
                            const std::optional<SDL_FRect>& compositeRect) {
  if (compositeRect.has_value()) {
    renderer->CompositeSceneToWindow(sdlRenderer, &*compositeRect);
    return;
  }
  const auto& viewportInfo = registry->Get<ViewportInfo>();
  const SDL_FRect destRect{viewportInfo.x, viewportInfo.y, viewportInfo.width, viewportInfo.height};
  renderer->CompositeSceneToWindow(sdlRenderer, &destRect);
}

}  // namespace

void FrameLoop::DispatchKeyInput(const SDL_KeyboardEvent& keyEvent) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput() && keyEvent.key != SDLK_ESCAPE) {
    return;
  }
  if (recorder != nullptr && recorder->IsRecording()) {
    recorder->RecordKey(keyEvent.scancode, keyEvent.key, keyEvent.mod, keyEvent.down);
  }
  SDL_KeyboardEvent copy = keyEvent;
  KeyInputEvent keyInputEvent = GetKeyInputEvent(&copy);
  if (auto* uiButtons = registry_ ? registry_->TryGet<UIButtonSystem>() : nullptr;
      uiButtons != nullptr && uiButtons->HasActiveTextInput()) {
    uiButtons->HandleTextInputKey(keyInputEvent);
    return;
  }
  event_bus_->EmitEvent<KeyInputEvent>(keyInputEvent);
}

void FrameLoop::DispatchTextInput(const SDL_TextInputEvent& textEvent) {
  if (event_bus_ == nullptr || textEvent.text == nullptr || textEvent.text[0] == '\0') {
    return;
  }
  if (const auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
      recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  event_bus_->EmitEvent<TextInputEvent>(std::string(textEvent.text));
}

void FrameLoop::DispatchTextEditing(const SDL_TextEditingEvent& editEvent) {
  if (event_bus_ == nullptr) {
    return;
  }
  if (const auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
      recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  event_bus_->EmitEvent<TextEditingEvent>(editEvent.text != nullptr ? std::string(editEvent.text) : std::string{},
                                          editEvent.start, editEvent.length);
}

void FrameLoop::DispatchMouseButtonInput(const SDL_MouseButtonEvent& buttonEvent) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  if (recorder != nullptr && recorder->IsRecording()) {
    recorder->RecordMouseButton(buttonEvent.button, buttonEvent.x, buttonEvent.y, buttonEvent.down);
  }
  SDL_MouseButtonEvent mouseButtonEvent = buttonEvent;
  event_bus_->EmitEvent<MouseInputEvent>(mouseButtonEvent);
}

void FrameLoop::DispatchMouseMotionInput(const SDL_MouseMotionEvent& motionEvent) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  if (recorder != nullptr && recorder->IsRecording()) {
    recorder->RecordMouseMotion(motionEvent.x, motionEvent.y);
  }
  SDL_MouseButtonEvent motionAsMouse{};
  motionAsMouse.type = SDL_EVENT_MOUSE_MOTION;
  motionAsMouse.x = motionEvent.x;
  motionAsMouse.y = motionEvent.y;
  event_bus_->EmitEvent<MouseInputEvent>(motionAsMouse);
}

void FrameLoop::DispatchMouseWheelInput(const SDL_MouseWheelEvent& wheelEvent) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  if (recorder != nullptr && recorder->IsRecording()) {
    recorder->RecordMouseWheel(wheelEvent.x, wheelEvent.y);
  }
  event_bus_->EmitEvent<MouseWheelEvent>(wheelEvent.x, wheelEvent.y);
}

void FrameLoop::DispatchAudioDeviceEvent(const SDL_AudioDeviceEvent& deviceEvent) {
  auto* audioSysPtr = registry_ ? registry_->TryGet<AudioSystem*>() : nullptr;
  if (audioSysPtr != nullptr && *audioSysPtr != nullptr) {
    (*audioSysPtr)->HandleAudioDeviceEvent(deviceEvent);
  }
}

void FrameLoop::HandleGamepadAxisInput(const SDL_GamepadAxisEvent& axisEvent, InputSystem* inputSys) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  if (recorder != nullptr && recorder->IsRecording()) {
    const float denom = (axisEvent.value < 0) ? 32768.0f : 32767.0f;
    const float norm = static_cast<float>(axisEvent.value) / denom;
    recorder->RecordGamepadAxis(static_cast<SDL_GamepadAxis>(axisEvent.axis), norm);
  }
  HandleGamepadAxisMotionEvent(axisEvent, inputSys);
}

void FrameLoop::HandleGamepadButtonInput(const SDL_GamepadButtonEvent& buttonEvent) {
  auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->ShouldSuppressLiveInput()) {
    return;
  }
  const auto btn = static_cast<SDL_GamepadButton>(buttonEvent.button);
  if (recorder != nullptr && recorder->IsRecording()) {
    recorder->RecordGamepadButton(buttonEvent.which, btn, buttonEvent.down);
  }
  const char* rawName = SDL_GetGamepadStringForButton(btn);
  std::string name = rawName ? InputSystem::CanonicalizeGamepadButton(rawName) : "";
  GamepadButtonEvent gamepadEvent(buttonEvent.which, btn, std::move(name), buttonEvent.down);
  event_bus_->EmitEvent<GamepadButtonEvent>(gamepadEvent);
}

void FrameLoop::HandleGamepadEvent(const SDL_Event& event) {
  auto* inputSys = registry_->TryGet<InputSystem>();
  switch (event.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
      HandleGamepadAddedEvent(event.gdevice.which, registry_, inputSys);
      return;
    case SDL_EVENT_GAMEPAD_REMOVED:
      HandleGamepadRemovedEvent(event.gdevice.which, inputSys);
      return;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      HandleGamepadAxisInput(event.gaxis, inputSys);
      return;
    default:
      HandleGamepadButtonInput(event.gbutton);
      return;
  }
}

bool FrameLoop::IsHeadlessRuntime() const {
  if (game_ != nullptr && game_->IsHeadless()) {
    return true;
  }
  if (registry_ != nullptr) {
    if (const auto* config = registry_->TryGet<GameConfig>()) {
      return config->GetEngineOptions().headless;
    }
  }
  return false;
}

void FrameLoop::ClearStickyInputsOnFocusLoss() {
  if (registry_ == nullptr) {
    return;
  }
  if (auto* inputSys = registry_->TryGet<InputSystem>()) {
    inputSys->ClearHeldInputs();
    inputSys->OnWindowFocusLost();
  }
  if (auto* uiButtons = registry_->TryGet<UIButtonSystem>()) {
    uiButtons->OnWindowFocusLost();
  }
}

void FrameLoop::SetExternalOverlayActive(const bool active) {
  if (external_overlay_active_ == active) {
    return;
  }
  external_overlay_active_ = active;
  if (active) {
    ClearStickyInputsOnFocusLoss();
  } else {
    ResetAccumulator();
  }
  if (event_bus_ != nullptr) {
    event_bus_->EmitEvent<WindowLifecycleEvent>(
        window_focused_, window_minimized_, window_occluded_, external_overlay_active_,
        active ? WindowLifecycleEvent::Reason::OverlayOpened : WindowLifecycleEvent::Reason::OverlayClosed);
  }
}

bool FrameLoop::HandleWindowLifecycleEvent(const Uint32 eventType) {
  if (IsHeadlessRuntime()) {
    return eventType == SDL_EVENT_WINDOW_FOCUS_LOST || eventType == SDL_EVENT_WINDOW_FOCUS_GAINED ||
           eventType == SDL_EVENT_WINDOW_MINIMIZED || eventType == SDL_EVENT_WINDOW_OCCLUDED ||
           eventType == SDL_EVENT_WINDOW_EXPOSED || eventType == SDL_EVENT_WINDOW_MOUSE_LEAVE;
  }

  std::optional<WindowLifecycleEvent::Reason> reason;
  switch (eventType) {
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      window_focused_ = false;
      ClearStickyInputsOnFocusLoss();
      reason = WindowLifecycleEvent::Reason::FocusLost;
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      window_focused_ = true;
      ResetAccumulator();
      reason = WindowLifecycleEvent::Reason::FocusGained;
      break;
    case SDL_EVENT_WINDOW_MINIMIZED:
      window_minimized_ = true;
      ClearStickyInputsOnFocusLoss();
      reason = WindowLifecycleEvent::Reason::Minimized;
      break;
    case SDL_EVENT_WINDOW_RESTORED:
      window_minimized_ = false;
      ResetAccumulator();
      reason = WindowLifecycleEvent::Reason::Restored;
      break;
    case SDL_EVENT_WINDOW_OCCLUDED:
      window_occluded_ = true;
      reason = WindowLifecycleEvent::Reason::Occluded;
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
      window_occluded_ = false;
      reason = WindowLifecycleEvent::Reason::Exposed;
      break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      if (registry_ != nullptr) {
        if (auto* uiButtons = registry_->TryGet<UIButtonSystem>()) {
          uiButtons->ClearHoverState();
        }
      }
      return true;
    default:
      return false;
  }

  if (reason.has_value() && event_bus_ != nullptr) {
    event_bus_->EmitEvent<WindowLifecycleEvent>(window_focused_, window_minimized_, window_occluded_,
                                                external_overlay_active_, *reason);
  }
  return eventType != SDL_EVENT_WINDOW_RESTORED;
}

void FrameLoop::HandleWindowEvent(const SDL_Event& event) {
  if (HandleWindowLifecycleEvent(event.type)) {
    return;
  }
  if (auto* userSettings = registry_->TryGet<octarine::UserSettings>()) {
    CaptureWindowStateOnEvent(*userSettings, runtime_->Window(), event.type);
  }
  if (!IsResizeOrDisplayEvent(event.type)) {
    return;
  }
  auto* config = registry_->TryGet<GameConfig>();
  if (config == nullptr) {
    return;
  }
  SyncSceneTargetAndScale(*config);
  if (auto* viewportInfo = registry_->TryGet<ViewportInfo>()) {
    SyncViewportRectFromWindow(runtime_->Window(), runtime_->SdlRenderer(), *config, registry_, *viewportInfo);
  }
  if (event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED && runtime_->SdlRenderer() != nullptr) {
    Renderer::ApplyVSync(runtime_->SdlRenderer(), config->GetEngineOptions().vsync);
  }
}

float FrameLoop::ComputeEffectiveMasterGain(const EngineOptions& options, const bool windowFocused,
                                            const bool windowMinimized) noexcept {
  if (!options.audioEnabled) {
    return 0.0F;
  }
  const bool mutedForBackground = options.muteInBackground && (!windowFocused || windowMinimized);
  const float bgMultiplier = mutedForBackground ? 0.0F : 1.0F;
  return std::max(0.0F, options.masterVolume) * bgMultiplier;
}

void FrameLoop::SyncAudioGain(const EngineOptions& options) {
  // Master volume + mute live at the mixer level so they apply to every track (including loops
  // already playing). Synced every frame - and outside the pause gate - so toggling mute or
  // losing focus reacts immediately without mutating options.audioEnabled.
  if (auto* ctx = registry_->TryGet<EngineContext>(); ctx != nullptr && ctx->mixer != nullptr) {
    MIX_SetMixerGain(ctx->mixer, ComputeEffectiveMasterGain(options, window_focused_, window_minimized_));
  }
  if (auto* audioSysPtr = registry_->TryGet<AudioSystem*>(); audioSysPtr != nullptr && *audioSysPtr != nullptr) {
    (*audioSysPtr)->UpdateMixer(last_frame_dt_);
  }
}

#ifndef OCTARINE_SHIPPED
namespace {

void PollParticleAndShaderHotReload(Registry& registry, const float deltaTime, const float pollSeconds) {
  if (auto* shaderReload = registry.TryGet<ShaderHotReload>()) {
    if (auto* materials = registry.TryGet<MaterialRegistry>()) {
      shaderReload->Tick(*materials, registry.TryGet<AssetManager>(), deltaTime, pollSeconds);
    }
  }
  auto* particleReload = registry.TryGet<octarine::particles::ParticleEffectHotReload>();
  auto* particleWorld = registry.TryGet<octarine::particles::ParticleWorld>();
  if (particleReload != nullptr && particleWorld != nullptr) {
    auto* assets = registry.TryGet<AssetManager>();
    if (particleReload->Tick(*particleWorld, assets, deltaTime, pollSeconds) > 0U) {
      particleWorld->RefreshTextures(assets);
      particleWorld->RefreshMaterials(registry.TryGet<MaterialRegistry>());
    }
  }
}

}  // namespace
#endif

void FrameLoop::PollHotReload([[maybe_unused]] const EngineOptions& options, [[maybe_unused]] const float deltaTime) {
#ifndef OCTARINE_SHIPPED
  // Run hot reload even when paused - authors iterate code with the game paused all the time,
  // and the swap is cheap. Uses real deltaTime (not time-scaled) so the poll cadence is stable.
  if (!options.hotReloadEnabled) return;
  if (auto* hotReload = registry_->TryGet<ScriptHotReload>()) {
    hotReload->Tick(*registry_, lua_, deltaTime, options.hotReloadPollSeconds);
  }
  if (auto* moduleReload = registry_->TryGet<octarine::LuaScriptHotReloadTracker>()) {
    moduleReload->Tick(sol::state_view(lua_.lua_state()), deltaTime, options.hotReloadPollSeconds);
  }
  if (auto* assetReload = registry_->TryGet<AssetHotReload>()) {
    auto& ctx = registry_->Get<EngineContext>();
    assetReload->Tick(registry_->Get<AssetManager>(), ctx.sdlRenderer, ctx.mixer, deltaTime,
                      options.hotReloadPollSeconds);
  }
  PollParticleAndShaderHotReload(*registry_, deltaTime, options.hotReloadPollSeconds);
  if (auto* uiRuntime = registry_->TryGet<UIRuntime>()) {
    uiRuntime->PollHotReload(deltaTime, options.hotReloadPollSeconds);
  }
  if (auto* uiPreviewer = registry_->TryGet<UIPreviewer>()) {
    uiPreviewer->PollMockHotReload(deltaTime, options.hotReloadPollSeconds);
  }
  if (auto* tilemap = registry_->TryGet<TilemapSystem>()) {
    tilemap->PollHotReload(*registry_, deltaTime, options.hotReloadPollSeconds);
  }
#endif
}

namespace {
constexpr float kMinMaxFrameDt = 0.001F;
constexpr float kMaxTimeScale = 8.0F;
constexpr float kDefaultFixedStepDt = 1.0F / 60.0F;

float ComputeFastForwardStepDt(const EngineOptions& options) {
  return options.fixedStepDt > 0.0F ? options.fixedStepDt : kDefaultFixedStepDt;
}

float QueryDisplayRefreshRate(SDL_Window* window) {
  if (window == nullptr) return 0.0F;
  const SDL_DisplayID displayId = SDL_GetDisplayForWindow(window);
  if (displayId == 0) return 0.0F;
  const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(displayId);
  return (mode != nullptr && mode->refresh_rate > 0.0F) ? mode->refresh_rate : 0.0F;
}

void PruneDeadAudioTracks(Registry* registry) {
  if (auto* trackCache = registry->TryGet<AudioTrackCache>()) {
    trackCache->PruneDeadEntities(*registry);
  }
}
}  // namespace

bool FrameLoop::ShouldSoftwareCapFps(const EngineOptions& options, const float displayRefreshHz) noexcept {
  if (options.fpsTarget <= 0) {
    return false;
  }
  if (!options.vsync) {
    return true;
  }
  return displayRefreshHz > 0.0F && static_cast<float>(options.fpsTarget) < (displayRefreshHz - 1.0F);
}

bool FrameLoop::CheckSceneSwapReset() {
  if (registry_ == nullptr) {
    return false;
  }
  const uint64_t clearGen = registry_->ClearUserEntitiesGeneration();
  if (clearGen != last_clear_generation_) {
    last_clear_generation_ = clearGen;
    ResetAccumulator();
    if (auto* uiButtons = registry_->TryGet<UIButtonSystem>()) {
      uiButtons->OnSceneUnload();
    }
    return true;
  }
  return false;
}

void FrameLoop::PublishTimingState() {
  if (registry_ == nullptr) {
    return;
  }
  if (auto* timing = registry_->TryGet<FrameTimingState>()) {
    timing->frameDt = last_frame_dt_;
    timing->simDt = last_sim_dt_;
    timing->simAlpha = last_sim_alpha_;
    timing->simClockDt = last_sim_clock_dt_;
  } else {
    registry_->Set<FrameTimingState>(
        FrameTimingState{last_frame_dt_, last_sim_dt_, last_sim_alpha_, last_sim_clock_dt_});
  }
}

void FrameLoop::RunPresentationPass(const float presentationDt) {
  if (auto* renderQueue = registry_->TryGet<RenderQueue>()) {
    renderQueue->Clear();
  }
  MaybeSyncPreviewBackdrop(registry_);
  registry_->UpdatePresentation(presentationDt);
}

bool FrameLoop::ShouldAbortMultiStep(const int step, const EngineOptions& options) {
  if (step == 0) {
    return false;
  }
  if (game_ != nullptr) {
    game_->FlushPendingSceneLoad();
  }
  return CheckSceneSwapReset() || (options.isPaused && !options.stepFrame);
}

void FrameLoop::ExecuteSingleSimStep(const int step, const float dt, InputSystem* inputSystem) {
  auto* recorder = registry_->TryGet<InputRecorder>();
  const bool wasPlayingBack = (recorder != nullptr && recorder->IsPlayingBack());
  if ((step == 0 || wasPlayingBack) && inputSystem != nullptr) {
    inputSystem->SetSimEdgePhase(true);
  }
  if (wasPlayingBack) {
    static_cast<void>(recorder->ApplyTickInputs(*event_bus_, inputSystem));
  }
  registry_->UpdateSimulation(dt);
  if (recorder != nullptr) {
    recorder->AdvanceTick();
  }
  PruneDeadAudioTracks(registry_);
  if ((step == 0 || wasPlayingBack) && inputSystem != nullptr) {
    inputSystem->ClearSimEdgeInput();
  }
}

int FrameLoop::RunFastForwardSteps(EngineOptions& options, InputSystem* inputSystem) {
  const int subSteps = std::max(1, options.simSubSteps);
  if (auto* collisionPtr = registry_->TryGet<KDTreeCollisionSystem*>(); collisionPtr && *collisionPtr) {
    (*collisionPtr)->SetActiveSubSteps(subSteps);
  }
  const float stepDt = ComputeFastForwardStepDt(options);
  last_sim_dt_ = stepDt;
  last_sim_alpha_ = 0.0F;

  int stepsExecuted = 0;
  for (int step = 0; step < subSteps; ++step) {
    if (ShouldAbortMultiStep(step, options)) {
      break;
    }
    ExecuteSingleSimStep(step, stepDt, inputSystem);
    ++stepsExecuted;
  }
  if (inputSystem != nullptr) {
    inputSystem->SetSimEdgePhase(false);
  }
  last_sim_clock_dt_ = stepDt * static_cast<float>(stepsExecuted);
  PublishTimingState();
  RunPresentationPass(stepDt);
  options.stepFrame = false;
  return stepsExecuted;
}

int FrameLoop::ComputePlannedFixedSteps(const float clampedFrameDt, const float fixedDt, const float clampedTimeScale,
                                        const int maxSteps, const bool stepFrame) {
  if (stepFrame) {
    return (clampedTimeScale > 0.0F) ? 1 : 0;
  }
  if (clampedTimeScale <= 0.0F) {
    return 0;
  }
  accumulator_ += clampedFrameDt * clampedTimeScale;
  int plannedSteps = 0;
  float simAcc = accumulator_;
  while (simAcc >= fixedDt && plannedSteps < maxSteps) {
    simAcc -= fixedDt;
    ++plannedSteps;
  }
  return plannedSteps;
}

namespace {

[[nodiscard]] float ComputeFixedSimClockDt(const EngineOptions& options, const float clampedFrameDt,
                                           const float fixedDt, const float clampedTimeScale) noexcept {
  if (options.isPaused && !options.stepFrame) {
    return 0.0F;
  }
  if (options.stepFrame) {
    return (clampedTimeScale > 0.0F) ? fixedDt : 0.0F;
  }
  return clampedFrameDt * clampedTimeScale;
}

}  // namespace

int FrameLoop::RunFixedTimestepSteps(const float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem) {
  const float fixedDt = options.fixedStepDt;
  const float clampedTimeScale = std::clamp(options.timeScale, 0.0F, kMaxTimeScale);
  const int maxSteps = std::clamp(options.maxSimStepsPerFrame, 1, 64);
  const int plannedSteps =
      ComputePlannedFixedSteps(clampedFrameDt, fixedDt, clampedTimeScale, maxSteps, options.stepFrame);

  if (auto* collisionPtr = registry_->TryGet<KDTreeCollisionSystem*>(); collisionPtr && *collisionPtr) {
    (*collisionPtr)->SetActiveSubSteps(std::max(1, plannedSteps));
  }

  int stepsExecuted = 0;
  for (int step = 0; step < plannedSteps; ++step) {
    if (ShouldAbortMultiStep(step, options)) {
      break;
    }
    ExecuteSingleSimStep(step, fixedDt, inputSystem);
    ++stepsExecuted;
    if (!options.stepFrame) {
      accumulator_ = std::max(0.0F, accumulator_ - fixedDt);
    }
  }
  if (inputSystem != nullptr) {
    inputSystem->SetSimEdgePhase(false);
  }

  if (!options.stepFrame && stepsExecuted == maxSteps && accumulator_ >= fixedDt) {
    accumulator_ = 0.0F;
  }

  last_sim_dt_ = stepsExecuted > 0 ? fixedDt : 0.0F;
  last_sim_alpha_ = std::clamp(accumulator_ / fixedDt, 0.0F, 1.0F);
  last_sim_clock_dt_ = ComputeFixedSimClockDt(options, clampedFrameDt, fixedDt, clampedTimeScale);
  PublishTimingState();
  RunPresentationPass(clampedFrameDt);
  options.stepFrame = false;
  return stepsExecuted;
}

int FrameLoop::RunVariableStep(const float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem) {
  const float clampedTimeScale = std::clamp(options.timeScale, 0.0F, kMaxTimeScale);
  if (auto* collisionPtr = registry_->TryGet<KDTreeCollisionSystem*>(); collisionPtr && *collisionPtr) {
    (*collisionPtr)->SetActiveSubSteps(1);
  }

  int stepsExecuted = 0;
  if (clampedTimeScale > 0.0F) {
    const float simDt = clampedFrameDt * clampedTimeScale;
    if (inputSystem != nullptr) {
      inputSystem->SetSimEdgePhase(true);
    }
    registry_->UpdateSimulation(simDt);
    PruneDeadAudioTracks(registry_);
    stepsExecuted = 1;
    last_sim_dt_ = simDt;
    if (inputSystem != nullptr) {
      inputSystem->ClearSimEdgeInput();
      inputSystem->SetSimEdgePhase(false);
    }
  } else {
    last_sim_dt_ = 0.0F;
  }

  last_sim_alpha_ = 0.0F;
  last_sim_clock_dt_ = (options.isPaused && !options.stepFrame) ? 0.0F : (clampedFrameDt * clampedTimeScale);
  PublishTimingState();
  RunPresentationPass(clampedFrameDt);
  options.stepFrame = false;
  return stepsExecuted;
}

int FrameLoop::ExecuteSimulationSteps(const float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem) {
  if (options.isPaused && !options.stepFrame) {
    last_sim_dt_ = 0.0F;
    last_sim_clock_dt_ = 0.0F;
    PublishTimingState();
    MaybeRenderPausedUiPreview(registry_);
#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
    static_cast<void>(octarine::debug::TickPausedParticleStudioPreview(*registry_, clampedFrameDt));
#endif
    return 0;
  }

  if (options.simSubSteps > 1 || (IsHeadlessRuntime() && options.fixedStepDt > 0.0F)) {
    return RunFastForwardSteps(options, inputSystem);
  }
  if (options.fixedStepDt > 0.0F) {
    return RunFixedTimestepSteps(clampedFrameDt, options, inputSystem);
  }
  return RunVariableStep(clampedFrameDt, options, inputSystem);
}

void FrameLoop::PrepareFrameContext(const EngineOptions& options, const float clampedFrameDt) {
  if (auto* ctx = registry_->TryGet<EngineContext>()) {
    ctx->perfStats = &perf_tracker_.GetStats();
    auto& gameConfig = registry_->Get<GameConfig>();
    SyncSceneTargetAndScale(gameConfig);
    if (!IsHeadlessRuntime() && runtime_ != nullptr) {
      UpdateViewportInfo(options.showDebugGUI);
    }
  }
  if (auto* uiButtons = registry_->TryGet<UIButtonSystem>()) {
    uiButtons->TickAnalogNavigation(clampedFrameDt);
    uiButtons->TickWidgets(clampedFrameDt);
  }
  if (registry_ != nullptr) {
    game_module::InvokeOnFrameTick(*registry_, clampedFrameDt);
  }
}

void FrameLoop::FinalizeFrameInput(const EngineOptions& options, InputSystem* inputSystem, const int stepsExecuted) {
  if (inputSystem == nullptr) {
    return;
  }
  // Preserve latched sim edges across 0-step frames in real-time fixed-step mode so a tap on a
  // 144Hz/240Hz frame is never dropped before Simulation observes it. Frame edges still clear
  // every frame so Presentation/UI never double-sees an edge.
  const float clampedTimeScale = std::clamp(options.timeScale, 0.0F, kMaxTimeScale);
  const bool preserveSimEdges = (stepsExecuted == 0) && !options.isPaused && (options.simSubSteps <= 1) &&
                                (options.fixedStepDt > 0.0F) && (clampedTimeScale > 0.0F);
  if (preserveSimEdges) {
    inputSystem->ClearFrameEdgeInput();
  } else {
    inputSystem->ClearPerFrameInput();
  }
}

void FrameLoop::CloseProfilingFrameIfOpen([[maybe_unused]] const float fallbackDeltaTime) {
#ifdef OCTARINE_PROFILING
  if (lua_profiler_frame_open_) {
    lua_profiler_frame_open_ = false;
    octarine::LuaProfiler::Instance().EndFrame(lua_.lua_state());
  }
#endif
#ifdef OCTARINE_ALLOC_TRACKING
  if (alloc_trace_frame_open_) {
    alloc_trace_frame_open_ = false;
    const Uint64 nowNs = SDL_GetTicksNS();
    const double frameMs = (alloc_trace_start_ns_ > 0U && nowNs >= alloc_trace_start_ns_)
                               ? (static_cast<double>(nowNs - alloc_trace_start_ns_) * 1e-6)
                               : (static_cast<double>(fallbackDeltaTime) * 1000.0);
    octarine::FrameAllocTracker::EndFrame(frameMs, lua_.lua_state());
  }
#endif
}

int FrameLoop::Update(const float deltaTime) {
  CloseProfilingFrameIfOpen(last_frame_dt_);
#ifdef OCTARINE_ALLOC_TRACKING
  alloc_trace_start_ns_ = SDL_GetTicksNS();
  alloc_trace_frame_open_ = true;
  octarine::FrameAllocTracker::BeginFrame(alloc_trace_frame_++);
#endif
#ifdef OCTARINE_PROFILING
  PerfUtils::ProfilingAccumulator::Clear();
  PerfUtils::PerfCounters::ResetValues();
  octarine::LuaProfiler::Instance().BeginFrame(lua_.lua_state());
  lua_profiler_frame_open_ = true;
#endif
  PROFILE_NAMED_SCOPE("Game::Update (total)");

  // Apply any scene swap requested during ProcessInput (UIButton clicks fire there) or by a script
  // last frame. Done here - before systems run, after event dispatch finished - so the swap is
  // outside every ForEach and the new scene's entities get their global transforms this same frame.
  // Runs regardless of pause so menu navigation works while the game is paused.
  if (game_ != nullptr) {
    game_->FlushPendingSceneLoad();
  }
  CheckSceneSwapReset();

#ifndef OCTARINE_SHIPPED
  if (auto* devListen = registry_->TryGet<octarine::dev::DevListenServer>()) {
    devListen->Pump();
  }
#endif

  auto& options = registry_->Get<GameConfig>().GetEngineOptions();
  if (was_paused_ && !options.isPaused) {
    ResetAccumulator();
  }
  was_paused_ = options.isPaused;

  const float sanitizedRawDt = (std::isfinite(deltaTime) && deltaTime >= 0.0F) ? deltaTime : 0.0F;
  const float maxFrameDt = std::max(kMinMaxFrameDt, options.maxFrameDt);
  const float clampedFrameDt = std::min(sanitizedRawDt, maxFrameDt);
  last_frame_dt_ = clampedFrameDt;

  SyncAudioGain(options);

  auto* inputSystem = registry_->TryGet<InputSystem>();
  if (inputSystem != nullptr) {
    inputSystem->BeginFrame();
  }
  PrepareFrameContext(options, clampedFrameDt);
  PollHotReload(options, clampedFrameDt);

  if (registry_ != nullptr) {
    registry_->BeginFrameSystemTimings();
  }
  const int stepsExecuted = ExecuteSimulationSteps(clampedFrameDt, options, inputSystem);
  PublishTimingState();
  FinalizeFrameInput(options, inputSystem, stepsExecuted);
  return stepsExecuted;
}

void FrameLoop::UpdateViewportInfo([[maybe_unused]] const bool showDebugGUI) {
  auto& viewportInfo = registry_->Get<ViewportInfo>();
  const auto& gameConfig = registry_->Get<GameConfig>();
  SyncViewportRectFromWindow(runtime_->Window(), runtime_->SdlRenderer(), gameConfig, registry_, viewportInfo,
                             runtime_->OffscreenWidth(), runtime_->OffscreenHeight());

  const bool effectiveFocused = window_focused_ && !window_minimized_ && !external_overlay_active_;
#ifdef OCTARINE_WITH_IMGUI
  const auto& io = ImGui::GetIO();
  if (!showDebugGUI && !RenderDebugGUISystem::HasActiveScriptErrorToast()) {
    viewportInfo.isHovered = effectiveFocused;
    viewportInfo.isFocused = effectiveFocused;
  } else {
    viewportInfo.isHovered = effectiveFocused && !io.WantCaptureMouse;
    viewportInfo.isFocused = effectiveFocused && !io.WantCaptureKeyboard;
  }
#else
  (void)showDebugGUI;
  viewportInfo.isHovered = effectiveFocused;
  viewportInfo.isFocused = effectiveFocused;
#endif
}

#ifndef OCTARINE_SHIPPED
void FrameLoop::ConfigureOneShotCapture(const std::string& capturePath, const std::string& auditJsonPath,
                                        const long captureFrame) {
  if (!capturePath.empty()) {
    capture_path_ = capturePath;
  }
  if (!auditJsonPath.empty()) {
    audit_json_path_ = auditJsonPath;
  }
  capture_frame_ = captureFrame;
  frame_index_ = 0;
  capture_done_ = false;
}

void FrameLoop::ConfigureOneShotMatrix(const std::string& outDir, const std::string& resolutionsCsv,
                                       const std::string& presetsCsv, const long captureFrame) {
  matrix_out_dir_ = outDir;
  matrix_resolutions_csv_ = resolutionsCsv;
  matrix_presets_csv_ = presetsCsv;
  capture_frame_ = captureFrame;
  frame_index_ = 0;
  capture_done_ = false;
}

bool FrameLoop::RenderAndCaptureToFile(const std::string& path) {
  if (path.empty() || runtime_->SdlRenderer() == nullptr) return false;
  auto& gameConfig = registry_->Get<GameConfig>();
  auto& opts = gameConfig.GetEngineOptions();
  auto& renderQueue = registry_->Get<RenderQueue>();

  const bool wasCaptureRender = force_capture_render_;
  force_capture_render_ = true;
  PrepareSceneTargetForWindow(*renderer_, runtime_->SdlRenderer(), gameConfig, &lua_, registry_, true);
  if (auto* ctx = registry_->TryGet<EngineContext>()) {
    ctx->sceneRenderScale = renderer_->GetRenderScale();
    ctx->sceneRenderScaleX = renderer_->GetRenderScaleX();
    ctx->sceneRenderScaleY = renderer_->GetRenderScaleY();
  }

  if (renderQueue.IsEmpty()) {
    if (auto* uiPreviewer = registry_->TryGet<UIPreviewer>(); uiPreviewer != nullptr && uiPreviewer->IsActive()) {
      uiPreviewer->RenderWhenPaused(*registry_);
    } else if (!opts.isPaused) {
      registry_->Update(0.0F);
    }
  }

  renderer_->BeginScene(runtime_->SdlRenderer());
  renderQueue.Sort();
  renderer_->DrawQueue(renderQueue, runtime_->SdlRenderer());
  renderer_->EndScene(runtime_->SdlRenderer(), false);
  const bool ok = renderer_->CaptureScene(runtime_->SdlRenderer(), path);
  renderQueue.Clear();
  force_capture_render_ = wasCaptureRender;
  return ok;
}
#endif

void FrameLoop::CheckHeadlessCapture() {
  // Headless / one-shot capture, audit, & matrix: once target frame is reached, write outputs and quit.
#ifndef OCTARINE_SHIPPED
  const bool hasWork = !capture_path_.empty() || !audit_json_path_.empty() || !matrix_out_dir_.empty();
  const std::string auditPath = audit_json_path_;
#else
  const bool hasWork = !capture_path_.empty();
  const std::string auditPath;
#endif
  if (!hasWork || capture_done_) return;

  if (frame_index_ >= capture_frame_) {
    if (!capture_path_.empty()) {
      EnsureParentDirectories(capture_path_);
      if (renderer_->CaptureScene(runtime_->SdlRenderer(), capture_path_)) {
        Logger::Info("FrameLoop: captured frame " + std::to_string(frame_index_) + " to " + capture_path_);
      }
    }
    WriteOneShotUiAuditJson(registry_, auditPath);
#ifndef OCTARINE_SHIPPED
    if (!matrix_out_dir_.empty()) {
      if (auto* uiPreviewer = registry_->TryGet<UIPreviewer>()) {
        static_cast<void>(
            uiPreviewer->RunPreviewMatrixJson(matrix_out_dir_, matrix_resolutions_csv_, matrix_presets_csv_));
        Logger::Info("FrameLoop: wrote UI preview matrix to " + matrix_out_dir_);
      }
    }
#endif
    capture_done_ = true;
    Game::Quit();
  }
  ++frame_index_;
}

namespace {
#ifdef OCTARINE_PROFILING
bool IsTruthyEnvValue(const std::string_view value) noexcept {
  return value == "1" || value == "true" || value == "TRUE" || value == "True" || value == "yes" || value == "YES" ||
         value == "on" || value == "ON";
}

bool ReadBoolEnvNoexcept(const char* name) noexcept {
#ifdef _MSC_VER
  char buf[32]{};
  size_t len = 0;
  if (getenv_s(&len, buf, sizeof(buf), name) != 0 || len <= 1) {
    return false;
  }
  return IsTruthyEnvValue(std::string_view(buf, len - 1));
#else
  const char* value = std::getenv(name);
  return value != nullptr && IsTruthyEnvValue(std::string_view(value));
#endif
}

bool IsGpuSyncTimingEnabled() noexcept {
#ifdef OCTARINE_SHIPPED
  return false;
#else
  static const bool kEnabled = ReadBoolEnvNoexcept("OCTARINE_GPU_SYNC_TIMING");
  return kEnabled;
#endif
}

bool IsProfileRenderQueueEnabled() noexcept {
#ifdef OCTARINE_SHIPPED
  return false;
#else
  static const bool kEnabled = ReadBoolEnvNoexcept("OCTARINE_PROFILE_RENDER_QUEUE");
  return kEnabled;
#endif
}

void PublishRenderQueueStatsCounters(const RenderQueueStats& rqStats) {
  PROFILE_COUNTER_SET("RenderQueue: Commands", static_cast<long long>(rqStats.commandCount));
  PROFILE_COUNTER_SET("RenderQueue: Batches", static_cast<long long>(rqStats.drawBatches));
  PROFILE_COUNTER_SET("RenderQueue: TextureSwitches", static_cast<long long>(rqStats.textureSwitches));
  PROFILE_COUNTER_SET("RenderQueue: BlendSwitches", static_cast<long long>(rqStats.blendSwitches));
  PROFILE_COUNTER_SET("RenderQueue: ClipSwitches", static_cast<long long>(rqStats.clipSwitches));
  PROFILE_COUNTER_SET("RenderQueue: MaterialSwitches", static_cast<long long>(rqStats.materialSwitches));
  PROFILE_COUNTER_SET("RenderQueue: TopologySwitches", static_cast<long long>(rqStats.topologySwitches));
  PROFILE_COUNTER_SET("RenderQueue: Vertices", static_cast<long long>(rqStats.totalVertices));
  PROFILE_COUNTER_SET("RenderQueue: Indices", static_cast<long long>(rqStats.totalIndices));
  PROFILE_COUNTER_SET("RenderQueue: KeysPerBatchX100",
                      static_cast<long long>(std::llround(rqStats.keysPerBatch * 100.0)));
}

void PublishParticleCounters(Registry* registry) {
  if (registry == nullptr) return;
  if (const auto* particleWorld = registry->TryGet<octarine::particles::ParticleWorld>()) {
    PROFILE_COUNTER_SET("Particles: LastBatchCount", static_cast<long long>(particleWorld->LastBatchCount()));
    PROFILE_COUNTER_SET("Particles: DroppedQuads", static_cast<long long>(particleWorld->DroppedQuads()));
  }
}

void PublishTextTexCountersOnly(Registry* registry) {
  if (registry == nullptr) return;
  if (auto* textCache = registry->TryGet<TextRenderCache>()) {
    PROFILE_COUNTER_SET("Render: TextTexCreates", static_cast<long long>(textCache->FrameTexCreates()));
    PROFILE_COUNTER_SET("Render: TextTexBytes", static_cast<long long>(textCache->FrameTexBytes()));
    textCache->ResetFrameStats();
  }
}

void PublishRenderFrameStatsCounters(Renderer* renderer, Registry* registry) {
  if (renderer == nullptr) return;
  renderer->FinalizeFrameStats();
  RenderFrameStats stats = renderer->GetFrameStats();
  if (registry != nullptr) {
    if (const auto* materials = registry->TryGet<MaterialRegistry>()) {
      const auto& matStats = materials->GetFrameStats();
      stats.gpuStateBinds = matStats.gpuStateBinds;
      stats.gpuStateRebuilds = matStats.gpuStateRebuilds;
      stats.uboUploads = matStats.uboUploads;
      stats.uboUploadBytes = matStats.uboUploadBytes;
    }
    if (auto* textCache = registry->TryGet<TextRenderCache>()) {
      stats.textTexCreates = textCache->FrameTexCreates();
      stats.textTexBytes = textCache->FrameTexBytes();
      textCache->ResetFrameStats();
    }
  }
  PROFILE_COUNTER_SET("Render: SdlDrawGeometry", static_cast<long long>(stats.sdlDrawGeometry));
  PROFILE_COUNTER_SET("Render: SdlDrawTexture", static_cast<long long>(stats.sdlDrawTexture));
  PROFILE_COUNTER_SET("Render: SdlDrawLines", static_cast<long long>(stats.sdlDrawLines));
  PROFILE_COUNTER_SET("Render: MaxVertsSplits", static_cast<long long>(stats.maxVertsSplits));
  PROFILE_COUNTER_SET("Render: RtSwitches", static_cast<long long>(stats.rtSwitches));
  PROFILE_COUNTER_SET("Render: RtClears", static_cast<long long>(stats.rtClears));
  PROFILE_COUNTER_SET("Render: FullscreenPasses", static_cast<long long>(stats.fullscreenPasses));
  PROFILE_COUNTER_SET("Render: GpuStateBinds", static_cast<long long>(stats.gpuStateBinds));
  PROFILE_COUNTER_SET("Render: GpuStateRebuilds", static_cast<long long>(stats.gpuStateRebuilds));
  PROFILE_COUNTER_SET("Render: UboUploads", static_cast<long long>(stats.uboUploads));
  PROFILE_COUNTER_SET("Render: UboUploadBytes", static_cast<long long>(stats.uboUploadBytes));
  PROFILE_COUNTER_SET("Render: TextTexCreates", static_cast<long long>(stats.textTexCreates));
  PROFILE_COUNTER_SET("Render: TextTexBytes", static_cast<long long>(stats.textTexBytes));
  PROFILE_COUNTER_SET("Render: EstimatedOverdrawX100", static_cast<long long>(stats.estimatedOverdrawX100));
}

void MaybeWaitGpuIdleAfterPresent(EngineRuntime* runtime) {
  if (runtime == nullptr || runtime->GpuDevice() == nullptr) {
    return;
  }
  if (!IsGpuSyncTimingEnabled() && !Renderer::IsGpuSyncPassesEnabled()) {
    return;
  }
  PerfUtils::ScopedTimer gpuWaitTimer("Render: GpuWaitIdle");
  if (runtime->SdlRenderer() != nullptr) {
    SDL_FlushRenderer(runtime->SdlRenderer());
  }
  SDL_WaitForGPUIdle(runtime->GpuDevice());
}
#endif

void PublishRenderTimingSnapshot(Registry* registry, const bool collectTiming, const double sortMs, const double drawMs,
                                 const Uint64 renderStartNs) noexcept {
  if (!collectTiming || registry == nullptr) {
    return;
  }
  if (auto* ctx = registry->TryGet<EngineContext>()) {
    ctx->renderTiming.sortMs = sortMs;
    ctx->renderTiming.drawMs = drawMs;
    ctx->renderTiming.totalMs = static_cast<double>(SDL_GetTicksNS() - renderStartNs) * 1e-6;
  }
}
}  // namespace

void FrameLoop::RenderHeadlessFrame(RenderQueue& renderQueue, [[maybe_unused]] const float deltaTime,
                                    const bool collectRenderTiming, const Uint64 renderStartNs) {
  double sortMs = 0.0;
#ifdef OCTARINE_PROFILING
  if (IsProfileRenderQueueEnabled()) {
    const Uint64 sortStartNs = SDL_GetTicksNS();
    {
      PerfUtils::ScopedTimer sortTimer("Render: Sort");
      renderQueue.Sort();
    }
    sortMs = static_cast<double>(SDL_GetTicksNS() - sortStartNs) * 1e-6;
    const auto rqStats = AnalyzeRenderQueue(renderQueue, renderer_->GetRenderScale());
    PublishRenderQueueStatsCounters(rqStats);
  }
  PublishParticleCounters(registry_);
  PublishTextTexCountersOnly(registry_);
#endif
  CapturePendingSafeScreenshots(false);
  DispatchCompletedSafeScreenshots();
  PROFILE_COUNTERS_REPORT();
  renderQueue.Clear();
  CheckHeadlessCapture();
  PublishRenderTimingSnapshot(registry_, collectRenderTiming, sortMs, 0.0, renderStartNs);
  CloseProfilingFrameIfOpen(deltaTime);
}

void FrameLoop::CompositeCurrentScene(const GameConfig& gameConfig, const std::optional<SDL_FRect>& compositeRect,
                                      const std::string& pendingPanelCapture,
                                      [[maybe_unused]] const bool isGpuOffscreen) {
  PROFILE_NAMED_SCOPE("Render: Composite");
#ifndef OCTARINE_SHIPPED
  if (isGpuOffscreen) {
    FinishPendingPanelCapture(renderer_, runtime_->SdlRenderer(), registry_, pendingPanelCapture);
    CapturePendingSafeScreenshots(true);
    static_cast<void>(renderer_->CompositeSceneOffscreen(runtime_->SdlRenderer()));
    return;
  }
#endif
  const bool clearBackbuffer = ShouldClearBackbuffer(runtime_->SdlRenderer(), gameConfig, compositeRect);
  renderer_->EndScene(runtime_->SdlRenderer(), clearBackbuffer);
  FinishPendingPanelCapture(renderer_, runtime_->SdlRenderer(), registry_, pendingPanelCapture);
  CapturePendingSafeScreenshots(true);
  UpdateViewportInfo(gameConfig.GetEngineOptions().showDebugGUI);
  CompositeSceneToTarget(renderer_, runtime_->SdlRenderer(), registry_, compositeRect);
}

void FrameLoop::RenderScenePasses(RenderQueue& renderQueue, const GameConfig& gameConfig,
                                  const bool collectRenderTiming, double& outSortMs, double& outDrawMs) {
#ifdef OCTARINE_PROFILING
  if (auto* materials = registry_->TryGet<MaterialRegistry>()) {
    materials->ResetFrameStats();
  }
#endif
  renderer_->BeginScene(runtime_->SdlRenderer());

  const Uint64 sortStartNs = collectRenderTiming ? SDL_GetTicksNS() : 0U;
  {
    PROFILE_NAMED_SCOPE("Render: Sort");
    renderQueue.Sort();
  }
  if (collectRenderTiming) {
    outSortMs = static_cast<double>(SDL_GetTicksNS() - sortStartNs) * 1e-6;
  }
#ifdef OCTARINE_PROFILING
  const auto rqStats = AnalyzeRenderQueue(renderQueue, renderer_->GetRenderScale());
  PublishRenderQueueStatsCounters(rqStats);
#endif

  const Uint64 drawStartNs = collectRenderTiming ? SDL_GetTicksNS() : 0U;
  {
    PROFILE_NAMED_SCOPE("Render: Draw");
    renderer_->DrawQueue(renderQueue, runtime_->SdlRenderer());
  }
  if (collectRenderTiming) {
    outDrawMs = static_cast<double>(SDL_GetTicksNS() - drawStartNs) * 1e-6;
  }

  if (gameConfig.GetEngineOptions().drawColliders) {
    draw_collider_system_.Draw(registry_);
  }
}

void FrameLoop::Render(const float deltaTime) {
  PROFILE_NAMED_SCOPE("Game::Render (total)");
#ifdef OCTARINE_PROFILING
  constexpr bool collectRenderTiming = true;
#else
  const bool collectRenderTiming = (registry_ != nullptr && registry_->IsSystemTimingEnabled());
#endif
  const Uint64 renderStartNs = collectRenderTiming ? SDL_GetTicksNS() : 0U;
  double sortMs = 0.0;
  double drawMs = 0.0;

  perf_tracker_.RecordFrame(deltaTime, registry_->GetUserEntityCount());
  auto& renderQueue = registry_->Get<RenderQueue>();
  auto& gameConfig = registry_->Get<GameConfig>();

  PROFILE_COUNTER_SET("RenderQueue: Size", static_cast<long long>(renderQueue.Size()));
  PROFILE_COUNTER_SET("Entities: User", static_cast<long long>(registry_->GetUserEntityCount()));

  const std::string pendingPanelCapture = ConsumePendingUiPreviewCapture(registry_);
#ifndef OCTARINE_SHIPPED
  const bool forceCaptureRender = force_capture_render_;
#else
  constexpr bool forceCaptureRender = false;
#endif
  const bool captureRequested = !capture_path_.empty() || !pendingPanelCapture.empty() || forceCaptureRender;
  const bool isGpuOffscreen = (runtime_ != nullptr && runtime_->IsGpuOffscreen());
  const bool isHeadless = !isGpuOffscreen && (game_->IsHeadless() || gameConfig.GetEngineOptions().headless);
  if (isHeadless && !captureRequested) {
    RenderHeadlessFrame(renderQueue, deltaTime, collectRenderTiming, renderStartNs);
    return;
  }

  const auto compositeRect = PrepareSceneTargetForWindow(*renderer_, runtime_->SdlRenderer(), gameConfig, &lua_,
                                                         registry_, !isGpuOffscreen && (isHeadless || captureRequested),
                                                         runtime_->OffscreenWidth(), runtime_->OffscreenHeight());
  if (auto* ctx = registry_->TryGet<EngineContext>()) {
    ctx->sceneRenderScale = renderer_->GetRenderScale();
    ctx->sceneRenderScaleX = renderer_->GetRenderScaleX();
    ctx->sceneRenderScaleY = renderer_->GetRenderScaleY();
  }

  RenderScenePasses(renderQueue, gameConfig, collectRenderTiming, sortMs, drawMs);
  CompositeCurrentScene(gameConfig, compositeRect, pendingPanelCapture, isGpuOffscreen);

  if (!isGpuOffscreen && !game_->IsBenchMode()) {
#ifdef OCTARINE_WITH_IMGUI
    RenderDebugGUISystem::Render(registry_, runtime_->SdlRenderer(), deltaTime);
#endif
  }

  {
    PROFILE_NAMED_SCOPE("Render: Present");
    renderer_->Present(runtime_->SdlRenderer());
  }
#ifdef OCTARINE_PROFILING
  MaybeWaitGpuIdleAfterPresent(runtime_);
  PublishRenderFrameStatsCounters(renderer_, registry_);
  PublishParticleCounters(registry_);
#endif
  DispatchCompletedSafeScreenshots();
  // Emit per-frame counters as COUNTER lines so headless bench runs can capture them
  // alongside TIMER lines. All systems for this frame have already written their values.
  PROFILE_COUNTERS_REPORT();
  renderQueue.Clear();

  CheckHeadlessCapture();
  PublishRenderTimingSnapshot(registry_, collectRenderTiming, sortMs, drawMs, renderStartNs);
  CloseProfilingFrameIfOpen(deltaTime);
}

float FrameLoop::WaitTime() {
  PROFILE_NAMED_SCOPE("Game::WaitTime");
  const auto& opts = registry_->Get<GameConfig>().GetEngineOptions();
  const float displayRefreshHz = (runtime_ != nullptr) ? QueryDisplayRefreshRate(runtime_->Window()) : 0.0F;
  if (window_minimized_ && !IsHeadlessRuntime()) {
    SDL_Delay(50);
  } else if (ShouldSoftwareCapFps(opts, displayRefreshHz)) {
    const Uint64 nsPerFrame = SDL_NS_PER_SECOND / static_cast<Uint64>(opts.fpsTarget);
    const Uint64 elapsedTime = SDL_GetTicksNS() - nanoseconds_previous_frame_;
    if (elapsedTime < nsPerFrame) {
      const Uint64 remaining = nsPerFrame - elapsedTime;
      // OS sleep for the bulk of the wait, reserving ~1.5ms for spin-wait to avoid
      // OS timer interrupt jitter/oversleeping on macOS and Windows schedulers.
      constexpr Uint64 kSleepMarginNs = 1'500'000;
      if (remaining > kSleepMarginNs) {
        SDL_DelayNS(remaining - kSleepMarginNs);
      }
      while (SDL_GetTicksNS() - nanoseconds_previous_frame_ < nsPerFrame) {
        SDL_CPUPauseInstruction();
      }
    }
  }

  const Uint64 now = SDL_GetTicksNS();
  const auto intermediate =
      static_cast<double>(now - nanoseconds_previous_frame_) / static_cast<double>(SDL_NS_PER_SECOND);
  const auto rawDeltaTime = static_cast<float>(intermediate);

  nanoseconds_previous_frame_ = now;

  return rawDeltaTime;
}

KeyInputEvent FrameLoop::GetKeyInputEvent(SDL_KeyboardEvent* event) {
  bool isPressed = event->down;
  return {event->key, event->mod, isPressed, event->scancode};
}
