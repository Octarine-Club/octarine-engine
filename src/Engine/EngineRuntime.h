#pragma once

#include <SDL3/SDL.h>

#include <functional>
#include <string>

#include "Game/EngineOptions.h"

class GameConfig;
class Renderer;

// Manages the platform and runtime lifecycle: SDL and TTF subsystem initialization,
// the main window and SDL renderer, ImGui backend setup, and orderly teardown.
// Keeps low-level platform handles separate from game configuration and runtime state.
class EngineRuntime {
 public:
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

  // SDL_Init(video/audio/events/gamepad) + TTF_Init. Returns false (logging the SDL error) on
  // failure so Game::Initialize can abort. When `headless` is true, sets SDL dummy video/audio hints.
  [[nodiscard]] bool InitSubsystems(bool headless = false);

  // Create the window + renderer (3-tier fallback: SDL_GPU_RENDERER -> standard -> software;
  // skips GPU when `headless` is true or `Standard`/`Software` is requested).
  // Returns false on failure; on success Window()/SdlRenderer() are non-null.
  [[nodiscard]] bool CreateWindow(const std::string& title, int width, int height, bool headless = false,
                                  bool resizable = true, bool applyDefaultIcon = true,
                                  RendererBackend backend = RendererBackend::AutoGpu,
                                  const std::function<void(SDL_Window*)>& beforeRendererCreate = nullptr);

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
  bool owns_gpu_device_ = false;
  bool is_gpu_renderer_ = false;
  bool sdl_initialized_ = false;
  bool ttf_initialized_ = false;
};
