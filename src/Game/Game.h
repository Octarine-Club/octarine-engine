#pragma once

#include <SDL3/SDL.h>

#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Engine/EngineRuntime.h"
#include "Engine/FrameLoop.h"
#include "Engine/SceneLoader.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "General/InstanceLock.h"
#include "Lua/LuaBindingContext.h"
#include "Renderer/Renderer.h"

class Registry;

class Game : public LuaBindingContext {
 public:
  Game();

  Game(const Game&) = delete;
  Game& operator=(const Game&) = delete;

  Game(Game&&) = delete;
  Game& operator=(Game&&) = delete;

  ~Game() override;

  bool Initialize(const std::string& assetPath);
  void Destroy();
  void Run();

  static constexpr float kDefaultStepDeltaTime = 1.0f / 60.0f;

  // Advances the game simulation by one tick with explicit deltaTime (defaults to 1/60s).
  // Enables headless simulation testing, deterministic replays, and step-debugging.
  void Step(float deltaTime = kDefaultStepDeltaTime);
  void StepTicks(uint32_t count, float deltaTime = kDefaultStepDeltaTime);

  void SetPaused(bool paused);
  [[nodiscard]] bool IsPaused() const;
  [[nodiscard]] uint64_t CurrentTick() const { return current_tick_; }

  // Headless asset bake (startup mode "bake"): scan the project at `assetPath` for assets, run its
  // startup script to derive every referenced asset id (validating each against the catalog), and
  // emit a scan-free `asset_manifest.lua` (relative paths) next to it. Creates no window, renderer,
  // audio, or game loop. Returns false (→ nonzero process exit, a CI gate) on a config/catalog/write
  // failure or any unresolved asset reference. Constructs its own headless Game internally.
  [[nodiscard]] static bool Bake(const std::string& assetPath, const std::string& scriptsOverrideDir = "");

  // True while running under the headless bake (`-m bake`). Asset-loading Lua globals
  // (`acquire_scene_assets`, `load_asset`) consult this to validate-and-count referenced ids
  // instead of uploading to a GPU/mixer that does not exist in this mode.
  [[nodiscard]] bool IsBakeMode() const override { return bake_mode_; }

  // Accumulate unresolved-reference failures found while a scene script runs under bake. Bake
  // sums these across the whole startup run and fails the process if any remain.
  void RecordBakeValidationFailures(int failures) override { bake_validation_failures_ += failures; }
  static void Quit() { s_is_running_ = false; }

  // LuaBindingContext shutdown hook (the `quit_game` global) — forwards to the static flag.
  void RequestQuit() override { Quit(); }
  void ReturnFocusToGame() override;
  void SetExternalOverlayActive(bool active) {
    if (frame_loop_) frame_loop_->SetExternalOverlayActive(active);
  }
  [[nodiscard]] bool IsWindowFocused() const { return frame_loop_ ? frame_loop_->IsWindowFocused() : true; }
  [[nodiscard]] bool IsWindowMinimized() const { return frame_loop_ ? frame_loop_->IsWindowMinimized() : false; }

  // Optional startup-mode hint exposed to Lua as `oct_startup_mode`. Empty string means
  // "no override" — the startup script can show its normal menu. Set by Main from the
  // --startup-mode flag; consumed by the game's bootstrap script. Benchmark startup modes
  // ("bench", "stress", or "*benchmark*") suppress debug UI rendering to avoid per-frame overhead.
  void SetStartupMode(const std::string& mode) { startup_mode_ = mode; }
  [[nodiscard]] bool IsBenchMode() const {
    return startup_mode_ == "bench" || startup_mode_ == "stress" ||
           startup_mode_.find("benchmark") != std::string::npos;
  }
  [[nodiscard]] bool IsUiPreviewMode() const { return startup_mode_ == "ui-preview"; }

  // Dev override (--use-manifest) letting a non-shipped binary load asset_manifest.lua instead of
  // scanning — the only way to exercise the manifest-load branch without producing a full package.
  // In a shipped build (OCTARINE_SHIPPED) the manifest is used unconditionally and this is moot.
  void SetUseManifest(bool useManifest) { use_manifest_ = useManifest; }
  void SetHeadless(bool headless) { headless_ = headless; }
  [[nodiscard]] bool IsHeadless() const { return headless_; }
  void SetRendererBackendOverride(RendererBackend backend) noexcept { renderer_backend_override_ = backend; }
  void SetDevMode(bool dev) { dev_mode_ = dev; }
  [[nodiscard]] bool IsDevMode() const { return dev_mode_; }
  void SetQuitOnError(bool quitOnError) { quit_on_error_ = quitOnError; }
  [[nodiscard]] bool IsQuitOnError() const { return quit_on_error_; }
  void SetLogFileEnabled(bool enabled) { force_file_log_ = enabled; }
  void SetAllowMultipleInstances(bool allow) { allow_multiple_instances_ = allow; }
  void SetCrashHandlerEnabled(bool enabled) { force_crash_handler_ = enabled; }
  [[nodiscard]] bool ExitedForAlreadyRunning() const { return exited_already_running_; }
  void MarkFatalError() override { has_fatal_error_ = true; }
  [[nodiscard]] bool HasFatalError() const override { return has_fatal_error_; }
  void SetFatalErrorMessage(std::string title, std::string detail);
  [[nodiscard]] const std::string& FatalErrorTitle() const { return fatal_error_title_; }
  [[nodiscard]] const std::string& FatalErrorDetail() const { return fatal_error_detail_; }
  bool RequestSafeScreenshot(const std::string& relativeSubpath, FrameLoop::SafeScreenshotCallback onComplete);

  struct UiPreviewCliOptions {
    std::string file{};
    std::string mockScript{};
    std::string preset{};
    int width{0};
    int height{0};
    std::string capturePath{};
    std::string auditJsonPath{};
    std::string matrixOutDir{};
    std::string resolutionsCsv{};
    std::string presetsCsv{};
    float minFontPx{0.0F};
    bool pseudoLoc{false};

    [[nodiscard]] bool HasAnyTrigger() const noexcept {
      return !file.empty() || !capturePath.empty() || !auditJsonPath.empty() || !matrixOutDir.empty() ||
             !preset.empty();
    }
  };

  static bool TryConsumeUiPreviewFlag(const std::string& arg, const std::string& nextVal, bool hasNextVal,
                                      UiPreviewCliOptions& out, bool& consumedNext, bool& parseError);

#ifndef OCTARINE_SHIPPED
  // Dev-only: opt into the DevListenServer. port=0 leaves the server stopped; >0 binds on
  // 127.0.0.1:<port>. Called by Main from --dev-listen and stripped from shipped binaries.
  void SetDevListen(int port) { dev_listen_port_ = port; }
  // Dev-only: render using a real hardware SDL_GPUDevice + windowless offscreen SDL_Renderer
  // (SDL_CreateGPURenderer(device, nullptr)) of target pixel size width x height (0 = project default).
  void SetGpuOffscreen(bool enabled, int width = 0, int height = 0) noexcept {
    gpu_offscreen_ = enabled;
    gpu_offscreen_width_ = width;
    gpu_offscreen_height_ = height;
  }
  [[nodiscard]] bool IsGpuOffscreen() const noexcept { return gpu_offscreen_; }
  void SetUiPreviewOptions(const UiPreviewCliOptions& cliOpts);
  void SetUiPreviewOptions(const std::string& file, const std::string& mockScript, int width, int height,
                           const std::string& capturePath, const std::string& auditJsonPath);
  [[nodiscard]] bool CaptureFrameToFile(const std::string& path) override;
#else
  [[nodiscard]] bool IsGpuOffscreen() const noexcept { return false; }
#endif

  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return runtime_.SdlRenderer(); }
  [[nodiscard]] SDL_Window* GetWindow() const { return runtime_.Window(); }

  [[nodiscard]] Registry* GetRegistry() const override { return registry_.get(); }
  [[nodiscard]] sol::state& GetLua() { return lua; }

  // Engine-level resource bundle (SDL handles, EventBus, AssetManager, GameConfig).
  // Lives as a Registry singleton — systems read it the same way via
  // `Registry::Get<EngineContext>()`. Game just forwards to the registry copy so
  // fields stay coherent across Initialize → Setup → AudioSystem::Init mutations.
  [[nodiscard]] EngineContext& GetContext() override { return registry_->Get<EngineContext>(); }
  [[nodiscard]] const EngineContext& GetContext() const { return registry_->Get<EngineContext>(); }

  // Scene lifecycle lives in SceneLoader; these LuaBindingContext overrides delegate so the
  // `scene.*` Lua module drives it through Game unchanged.
  void LoadScene(const std::string& scenePath) override { scene_loader_->RequestLoadScene(scenePath); }
  void ReloadScene() override { scene_loader_->ReloadScene(); }
  void StopScene() override { scene_loader_->StopScene(); }
  void TrackSceneAssets(const std::vector<std::string>& assetIds) override {
    scene_loader_->TrackSceneAssets(assetIds);
  }

  [[nodiscard]] bool IsSceneRunning() const { return scene_loader_->IsSceneRunning(); }

  // Sandbox roots for the Lua file-write module (storage.*).
  [[nodiscard]] std::string GetProjectPath() const override;
  std::string GetSaveDataPath() override;

  // Run any scene swap queued (deferred) during this frame's input/system passes. FrameLoop calls
  // this at the top of Update, before systems run, so the swap happens outside any ForEach.
  void FlushPendingSceneLoad() { scene_loader_->FlushPendingSceneLoad(); }

  // Captures live window/audio state (when not headless) and writes user_settings.ini.
  bool SaveUserSettings();

 private:
  void Setup();
  SystemId SetupLuaBindingsAndCatalog(GameConfig& gameConfig);
  void RegisterRenderAndAudioSystems(SystemId scriptSystemId);
  // Resolve the ImGui ini path, init the backend. Empty in non-ImGui builds.
  void InitImGuiBackend();
  // Start the dev-iterate TCP listener when --dev-listen was passed. Empty in shipped builds.
  // Non-const: installs the engine command handler capturing the non-const sol::state.
  void StartDevListenServer();
  // Size + create the window and the off-screen scene target. Returns false (→ Initialize aborts)
  // on window or render-target creation failure.
  [[nodiscard]] bool CreateWindowAndScene(bool projectLoaded);
#ifndef OCTARINE_SHIPPED
  [[nodiscard]] bool CreateOffscreenGpuScene(bool projectLoaded, GameConfig& gameConfig);
#endif
  void InstallDiagnosticsForSession(const std::string& saveDataPath, const GameConfig& gameConfig);
  void ApplyRuntimeOverrides(GameConfig& gameConfig) const;
  void ReleaseRendererAndRegistryResources();
  // Headless instance method behind the static Bake(): wires the minimal singleton + Lua surface
  // the startup script touches, force-scans the catalog, runs the startup script (which validates
  // its scene references via the bake-mode asset globals), then writes the manifest. Returns false
  // on a load/scan/write failure or any unresolved reference.
  [[nodiscard]] bool RunBakeValidation(const std::string& assetPath, const std::string& scriptsOverrideDir = "");

  EngineRuntime runtime_;
  static inline bool s_is_running_{false};
  bool is_setup_ = false;
  bool is_destroyed_ = false;
  uint64_t current_tick_ = 0;
  bool bake_mode_ = false;
  bool use_manifest_ = false;
  bool headless_ = false;
  std::optional<RendererBackend> renderer_backend_override_{};
  bool dev_mode_ = false;
  bool quit_on_error_ = false;
  bool force_file_log_ = false;
  bool allow_multiple_instances_ = false;
  bool force_crash_handler_ = false;
  bool exited_already_running_ = false;
  bool has_fatal_error_ = false;
  std::string fatal_error_title_{};
  std::string fatal_error_detail_{};
  uint64_t initial_error_seq_ = 0;
  octarine::InstanceLock instance_lock_;
#ifndef OCTARINE_SHIPPED
  int dev_listen_port_ = 0;
  int gpu_offscreen_width_ = 0;
  int gpu_offscreen_height_ = 0;
  std::string ui_preview_file_{};
  std::string ui_preview_mock_{};
  std::string ui_preview_preset_{};
  int ui_preview_width_ = 0;
  int ui_preview_height_ = 0;
  std::string ui_preview_capture_path_{};
  std::string ui_preview_audit_json_path_{};
  std::string ui_preview_matrix_out_dir_{};
  std::string ui_preview_resolutions_csv_{};
  std::string ui_preview_presets_csv_{};
  float ui_preview_min_font_px_ = 0.0F;
  bool gpu_offscreen_ = false;
  bool ui_preview_pseudo_loc_ = false;
#endif
  int bake_validation_failures_ = 0;

  sol::state lua;
  std::string startup_mode_;
  std::string save_data_path_;
  std::unique_ptr<Registry> registry_;
  std::unique_ptr<EventBus> event_bus_;
  std::unique_ptr<Renderer> renderer_;
  // Scene + frame helpers. Constructed in the Game ctor once registry_/renderer_ exist; they hold
  // non-owning refs back into Game's members, so they are declared last and torn down first.
  std::unique_ptr<SceneLoader> scene_loader_;
  std::unique_ptr<FrameLoop> frame_loop_;
};
