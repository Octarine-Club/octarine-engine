#pragma once

#include <SDL3/SDL.h>

#include <functional>
#include <memory>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "ECS/Query.h"
#include "EventBus/EventBus.h"
#include "General/PerformanceTracker.h"
#include "Systems/DrawColliderSystem.h"

class Game;
class GameConfig;
class Registry;
class Renderer;
class RenderQueue;
class EngineRuntime;
struct EngineOptions;
class InputSystem;
// Defined in Events/KeyInputEvent.h. Forward-declared (not included) because that header is not
// self-contained — it derives from EventBus's Event without including it, so pulling it here
// would force a fragile include order on every consumer of FrameLoop.h.
struct KeyInputEvent;

// Owns the per-frame loop body Game::Run drives: poll input, wait out the frame budget, update
// the ECS, and render. Game::Run keeps the while(running) loop and Setup/teardown; FrameLoop is
// the four phases plus the key-event handler that toggles the debug GUI / requests quit.
//
// Holds non-owning pointers to the engine pieces it touches (registry, event bus, renderer, the
// SDL runtime) plus the Game it runs the frame loop for. Constructed by Game once those
// exist; the debug-collider query is built here so it isn't reallocated per frame.
class FrameLoop {
 public:
  FrameLoop(Game* game, Registry* registry, EventBus* eventBus, Renderer* renderer, EngineRuntime* runtime,
            sol::state& lua);

  FrameLoop(const FrameLoop&) = delete;
  FrameLoop& operator=(const FrameLoop&) = delete;
  FrameLoop(FrameLoop&&) = delete;
  FrameLoop& operator=(FrameLoop&&) = delete;

  ~FrameLoop();

  // Seed the previous-frame tick so the first WaitTime() yields a sane delta. Call once right
  // before entering the loop.
  void Begin();

  void ProcessInput();
  // Runs one rendered frame worth of simulation (simSubSteps fixed steps when fast-forwarding).
  // Returns the number of simulation steps actually executed (0 when paused).
  int Update(float deltaTime);
  void Render(float deltaTime);
  // Closes any open LuaProfiler / FrameAllocTracker frame window (used when Render is skipped
  // during multi-tick StepTicks or early abort).
  void CloseProfilingFrameIfOpen(float fallbackDeltaTime = 0.0F);
  [[nodiscard]] float WaitTime();

  void SetExternalOverlayActive(bool active);
  [[nodiscard]] bool IsWindowFocused() const noexcept {
    return window_focused_ && !window_minimized_ && !external_overlay_active_;
  }
  [[nodiscard]] bool IsWindowMinimized() const noexcept { return window_minimized_; }
  [[nodiscard]] static float ComputeEffectiveMasterGain(const EngineOptions& options, bool windowFocused,
                                                        bool windowMinimized) noexcept;
  [[nodiscard]] static bool ShouldSoftwareCapFps(const EngineOptions& options, float displayRefreshHz) noexcept;

  void ResetAccumulator() noexcept {
    accumulator_ = 0.0F;
    last_sim_alpha_ = 0.0F;
  }
  [[nodiscard]] float LastFrameDt() const noexcept { return last_frame_dt_; }
  [[nodiscard]] float LastSimDt() const noexcept { return last_sim_dt_; }
  [[nodiscard]] float LastSimAlpha() const noexcept { return last_sim_alpha_; }
  [[nodiscard]] float LastSimClockDt() const noexcept { return last_sim_clock_dt_; }
  [[nodiscard]] float Accumulator() const noexcept { return accumulator_; }

  using SafeScreenshotCallback = std::function<void(bool, const std::string&)>;

  // Queues a shipped-safe deferred next-frame screenshot capture sandboxed inside
  // <saveDataPath>/diagnostics/ or <saveDataPath>/screenshots/.
  // If the path is rejected, headless mode is active, or no SDL renderer is available,
  // invokes onComplete(false, "") synchronously and returns false.
  bool RequestSafeScreenshot(const std::string& saveDataPath, const std::string& relativeSubpath,
                             SafeScreenshotCallback onComplete);

  // Validates and resolves a sandboxed screenshot path under <saveDataPath>/diagnostics/ or
  // <saveDataPath>/screenshots/, rejecting '..', absolute paths, drive letters, and escaping symlinks.
  [[nodiscard]] static std::string ResolveSafeScreenshotPath(const std::string& saveDataPath,
                                                             const std::string& relativeSubpath);

#ifndef OCTARINE_SHIPPED
  void ConfigureOneShotCapture(const std::string& capturePath, const std::string& auditJsonPath, long captureFrame = 2);
  void ConfigureOneShotMatrix(const std::string& outDir, const std::string& resolutionsCsv,
                              const std::string& presetsCsv, long captureFrame = 2);
  [[nodiscard]] bool RenderAndCaptureToFile(const std::string& path);
#endif

 private:
  struct PendingSafeScreenshot {
    std::string fullPath{};
    SafeScreenshotCallback onComplete{};
  };
  struct CompletedSafeScreenshot {
    bool ok = false;
    std::string fullPath{};
    SafeScreenshotCallback onComplete{};
  };

  static KeyInputEvent GetKeyInputEvent(SDL_KeyboardEvent* event);
  void CapturePendingSafeScreenshots(bool captureAvailable);
  void DispatchCompletedSafeScreenshots();
  void SyncSceneTargetAndScale(GameConfig& config);
  void HandleWindowEvent(const SDL_Event& event);
  bool HandleWindowLifecycleEvent(Uint32 eventType);
  void ClearStickyInputsOnFocusLoss();
  [[nodiscard]] bool IsHeadlessRuntime() const;
  void HandleGamepadEvent(const SDL_Event& event);
  void DispatchKeyInput(const SDL_KeyboardEvent& keyEvent);
  void DispatchTextInput(const SDL_TextInputEvent& textEvent);
  void DispatchTextEditing(const SDL_TextEditingEvent& editEvent);
  void DispatchMouseButtonInput(const SDL_MouseButtonEvent& buttonEvent);
  void DispatchMouseMotionInput(const SDL_MouseMotionEvent& motionEvent);
  void DispatchMouseWheelInput(const SDL_MouseWheelEvent& wheelEvent);
  void DispatchAudioDeviceEvent(const SDL_AudioDeviceEvent& deviceEvent);
  void HandleGamepadAxisInput(const SDL_GamepadAxisEvent& axisEvent, InputSystem* inputSys);
  void HandleGamepadButtonInput(const SDL_GamepadButtonEvent& buttonEvent);
#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
  struct CachedToggleKey {
    std::string name{};
    SDL_Keycode key = SDLK_UNKNOWN;
    SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN;
    bool resolved = false;
  };
  bool MatchesDebugToggleKey(const SDL_KeyboardEvent& key, const std::string& keyName);
  bool TryToggleDebugGui(const SDL_KeyboardEvent& key);
  bool TryDispatchDebugShortcut(const SDL_KeyboardEvent& key);
#endif
  void UpdateViewportInfo(bool showDebugGUI);
  void CheckHeadlessCapture();
  void SyncAudioGain(const EngineOptions& options);
  void PollHotReload(const EngineOptions& options, float deltaTime);
  bool CheckSceneSwapReset();
  void PublishTimingState();
  void PrepareFrameContext(const EngineOptions& options, float clampedFrameDt);
  void FinalizeFrameInput(const EngineOptions& options, InputSystem* inputSystem, int stepsExecuted);
  bool ShouldAbortMultiStep(int step, const EngineOptions& options);
  int ComputePlannedFixedSteps(float clampedFrameDt, float fixedDt, float clampedTimeScale, int maxSteps,
                               bool stepFrame);
  void ExecuteSingleSimStep(int step, float dt, InputSystem* inputSystem);
  void RunPresentationPass(float presentationDt);
  int RunFastForwardSteps(EngineOptions& options, InputSystem* inputSystem);
  int RunFixedTimestepSteps(float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem);
  int RunVariableStep(float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem);
  int ExecuteSimulationSteps(float clampedFrameDt, EngineOptions& options, InputSystem* inputSystem);
  void RenderHeadlessFrame(RenderQueue& renderQueue, float deltaTime, bool collectRenderTiming, Uint64 renderStartNs);
  void RenderScenePasses(RenderQueue& renderQueue, const GameConfig& gameConfig, bool collectRenderTiming,
                         double& outSortMs, double& outDrawMs);
  void CompositeCurrentScene(const GameConfig& gameConfig, const std::optional<SDL_FRect>& compositeRect,
                             const std::string& pendingPanelCapture, bool isGpuOffscreen);

  Game* game_;
  Registry* registry_;
  EventBus* event_bus_;
  Renderer* renderer_;
  EngineRuntime* runtime_;
  [[maybe_unused]] sol::state& lua_;
  // Nanosecond ticks (SDL_GetTicksNS) — ms granularity rounds sub-millisecond frames to a zero
  // deltaTime when FpsTarget=0 lets the loop run uncapped.
  Uint64 nanoseconds_previous_frame_ = 0;
  DrawColliderSystem draw_collider_system_;
  PerformanceTracker perf_tracker_;

  // Headless frame-capture (env-driven). When OCTARINE_CAPTURE_PATH is set, the
  // loop renders up to OCTARINE_CAPTURE_FRAME (default 180 ≈ 3s @60fps, past the stress warmup),
  // writes that frame's scene texture to the path as BMP, then quits. Lets a headless run produce
  // a viewable rendered frame.
  static constexpr long kDefaultCaptureFrame = 180;  // ≈3s @60fps, past the stress warmup
  std::string capture_path_{};
#ifndef OCTARINE_SHIPPED
  std::string audit_json_path_{};
  std::string matrix_out_dir_{};
  std::string matrix_resolutions_csv_{};
  std::string matrix_presets_csv_{};
  bool force_capture_render_ = false;
#endif
#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
  CachedToggleKey debug_toggle_key_cache_{};
#endif
  long capture_frame_ = kDefaultCaptureFrame;
  long frame_index_ = 0;
  bool capture_done_ = false;
  bool window_focused_ = true;
  bool window_minimized_ = false;
  bool window_occluded_ = false;
  bool external_overlay_active_ = false;
  bool was_paused_ = false;
  float accumulator_ = 0.0F;
  float last_frame_dt_ = 0.0F;
  float last_sim_dt_ = 0.0F;
  float last_sim_alpha_ = 0.0F;
  float last_sim_clock_dt_ = 0.0F;
  uint64_t last_clear_generation_ = 0;
#ifdef OCTARINE_PROFILING
  bool lua_profiler_frame_open_ = false;
#endif
#ifdef OCTARINE_ALLOC_TRACKING
  uint64_t alloc_trace_frame_ = 0;
  Uint64 alloc_trace_start_ns_ = 0;
  bool alloc_trace_frame_open_ = false;
#endif
  std::vector<PendingSafeScreenshot> pending_safe_screenshots_{};
  std::vector<CompletedSafeScreenshot> completed_safe_screenshots_{};
};
