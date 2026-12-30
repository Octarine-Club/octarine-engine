#pragma once

#include <SDL3/SDL.h>

#include <functional>
#include <string>
#include <string_view>

#include "Game/EngineOptions.h"

class GameConfig;
class Renderer;

// Manages the platform and runtime lifecycle: SDL and TTF subsystem initialization,
// the main window and SDL renderer, ImGui backend setup, and orderly teardown.
// Keeps low-level platform handles separate from game configuration and runtime state.
class EngineRuntime {
 public:
  static constexpr int kMaxOffscreenGpuDim = 8192;

  EngineRuntime() = default;

  EngineRuntime(const EngineRuntime&) = delete;
  EngineRuntime& operator=(const EngineRuntime&) = delete;
  EngineRuntime(EngineRuntime&&) = delete;
  EngineRuntime& operator=(EngineRuntime&&) = delete;

  ~EngineRuntime() {
    if (HasInitializedSubsystems()) {
      Shutdown();
    }
  }

  // Pure decision logic for SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN.
  // Shipped builds always return false. Non-shipped builds honor explicit env overrides
  // ("1"/"true" enables, "0"/"false" disables) and otherwise enable debug validation only
  // in Debug builds (isDebugBuild == true).
  [[nodiscard]] static bool ShouldEnableGpuDebugMode(bool isDebugBuild, bool isShippedBuild,
                                                     std::string_view envOverride = {}) noexcept;

  // Pure decision logic for SDL_PROP_GPU_DEVICE_CREATE_VERBOSE_BOOLEAN (false in shipped builds).
  [[nodiscard]] static constexpr bool ShouldEnableGpuVerboseLogging(const bool isShippedBuild) noexcept {
    return !isShippedBuild;
  }

#ifndef OCTARINE_SHIPPED
  // Strictly parses "<Width>x<Height>" (case-insensitive x/X) for --gpu-size.
  // Rejects empty strings, whitespace, signs, non-digits, <= 0, and dimensions > kMaxOffscreenGpuDim.
  [[nodiscard]] static bool ParseGpuOffscreenSize(std::string_view spec, int& outWidth, int& outHeight) noexcept;
#endif

  // SDL_Init(video/audio/events/gamepad) + TTF_Init. Returns false (logging the SDL error) on
  // failure so Game::Initialize can abort. When `headless` is true, sets SDL dummy video/audio hints.
  // When `gpuOffscreen` is true (non-shipped), sets dummy audio and falls back to offscreen/dummy
  // video driver only if native video initialization fails (e.g. headless SSH without DISPLAY).
  [[nodiscard]] bool InitSubsystems(bool headless = false, bool gpuOffscreen = false);

  // Create the window + renderer (3-tier fallback: SDL_GPU_RENDERER -> standard -> software;
  // skips GPU when `headless` is true or `Standard`/`Software` is requested).
  // Returns false on failure; on success Window()/SdlRenderer() are non-null.
  [[nodiscard]] bool CreateWindow(const std::string& title, int width, int height, bool headless = false,
                                  bool resizable = true, bool applyDefaultIcon = true,
                                  RendererBackend backend = RendererBackend::AutoGpu,
                                  const std::function<void(SDL_Window*)>& beforeRendererCreate = nullptr);

#ifndef OCTARINE_SHIPPED
  // Create a windowless hardware SDL_GPUDevice + offscreen SDL_Renderer via
  // SDL_CreateGPURenderer(device, nullptr) for compositor-free, VSync-free GPU profiling.
  [[nodiscard]] bool CreateOffscreenGpuRenderer(int width, int height);
  [[nodiscard]] bool IsGpuOffscreen() const noexcept { return is_gpu_offscreen_; }
  [[nodiscard]] int OffscreenWidth() const noexcept { return offscreen_width_; }
  [[nodiscard]] int OffscreenHeight() const noexcept { return offscreen_height_; }
#else
  [[nodiscard]] bool IsGpuOffscreen() const noexcept { return false; }
  [[nodiscard]] int OffscreenWidth() const noexcept { return 0; }
  [[nodiscard]] int OffscreenHeight() const noexcept { return 0; }
#endif

  [[nodiscard]] bool IsGpuRenderer() const noexcept { return is_gpu_renderer_; }
  [[nodiscard]] SDL_GPUDevice* GpuDevice() const noexcept { return gpu_device_; }

  // Set or replace the window icon from an in-memory PNG payload.
  // Returns false on invalid input or decoding failure.
  bool SetWindowIcon(const void* pngData, size_t pngSize);

  // Set or replace the window icon with the built-in Octarine Engine PNG icon.
  bool ApplyDefaultWindowIcon();

#ifdef OCTARINE_WITH_IMGUI
  // Stand up the ImGui context + SDL3/SDLRenderer3 backends and the nav config flags.
  // `iniPath` becomes io.IniFilename (must outlive the context). Fonts/style are the caller's
  // job afterwards (caller initializes font/style).
  void InitImGui(const char* iniPath);
#endif

  // Tear down the ImGui backend (if built) and destroy the renderer, window, and SDL/TTF subsystems.
  // Safe to call when CreateWindow was never reached (no-ops on null handles). Call AFTER the
  // owner has released anything that needs a live SDL renderer (scene target, GPU textures).
  void Shutdown();

  [[nodiscard]] bool HasInitializedSubsystems() const noexcept {
    return sdl_initialized_ || ttf_initialized_ || sdl_renderer_ != nullptr || window_ != nullptr;
  }

  [[nodiscard]] SDL_Window* Window() const { return window_; }
  [[nodiscard]] SDL_Renderer* SdlRenderer() const { return sdl_renderer_; }

 private:
  SDL_Window* window_ = nullptr;
  SDL_Renderer* sdl_renderer_ = nullptr;
  SDL_GPUDevice* gpu_device_ = nullptr;
#ifndef OCTARINE_SHIPPED
  int offscreen_width_ = 0;
  int offscreen_height_ = 0;
  bool is_gpu_offscreen_ = false;
#endif
  bool owns_gpu_device_ = false;
  bool is_gpu_renderer_ = false;
  bool sdl_initialized_ = false;
  bool ttf_initialized_ = false;
};
