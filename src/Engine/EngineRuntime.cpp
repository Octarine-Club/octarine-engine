#include "Engine/EngineRuntime.h"

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>

#include "General/Icons/OctarineIcon.h"
#include "General/Logger.h"

namespace {
constexpr int kMaxWindowIconDimPx = 256;

#ifndef OCTARINE_SHIPPED
std::string ReadRuntimeEnvVar(const char* name) {
#ifdef _MSC_VER
  char* env = nullptr;
  size_t len = 0;
  const bool found = _dupenv_s(&env, &len, name) == 0 && env != nullptr;
  std::string val = found ? std::string(env) : std::string();
  free(env);
  return val;
#else
  const char* env = std::getenv(name);
  return env != nullptr ? std::string(env) : std::string();
#endif
}

bool ParseBoundedPositiveDim(const std::string_view sv, int& outDim) noexcept {
  if (sv.empty()) {
    return false;
  }
  int value = 0;
  for (const char ch : sv) {
    if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
      return false;
    }
    value = value * 10 + (ch - '0');
    if (value > EngineRuntime::kMaxOffscreenGpuDim) {
      return false;
    }
  }
  if (value <= 0) {
    return false;
  }
  outDim = value;
  return true;
}
#endif

bool EqualsAsciiCaseInsensitive(const std::string_view a, const std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

SDL_Surface* DownscaleIconSurfaceIfNeeded(SDL_Surface* surface) {
  if (!surface || (surface->w <= kMaxWindowIconDimPx && surface->h <= kMaxWindowIconDimPx)) {
    return surface;
  }
  const int maxSide = std::max(surface->w, surface->h);
  const int targetW =
      std::max(1, static_cast<int>(std::lround(static_cast<double>(surface->w) * kMaxWindowIconDimPx / maxSide)));
  const int targetH =
      std::max(1, static_cast<int>(std::lround(static_cast<double>(surface->h) * kMaxWindowIconDimPx / maxSide)));
  SDL_Surface* scaled = SDL_ScaleSurface(surface, targetW, targetH, SDL_SCALEMODE_LINEAR);
  if (!scaled) {
    return surface;
  }
  SDL_DestroySurface(surface);
  return scaled;
}
SDL_WindowFlags ComputeWindowFlags(const bool headless, const bool resizable) noexcept {
  if (headless) {
    return SDL_WINDOW_HIDDEN;
  }
  SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;
  if (resizable) {
    flags |= SDL_WINDOW_RESIZABLE;
  }
  return flags;
}

SDL_GPUDevice* CreateCompatibleGpuDevice() {
  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN, true);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_METALLIB_BOOLEAN, true);
#ifdef SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN, true);
#endif
#ifdef OCTARINE_SHIPPED
  constexpr bool kDebugMode = false;
  constexpr bool kVerboseMode = EngineRuntime::ShouldEnableGpuVerboseLogging(true);
#else
#if !defined(NDEBUG)
  constexpr bool kIsDebugBuild = true;
#else
  constexpr bool kIsDebugBuild = false;
#endif
  const std::string gpuDebugEnv = ReadRuntimeEnvVar("OCTARINE_GPU_DEBUG");
  const bool kDebugMode = EngineRuntime::ShouldEnableGpuDebugMode(kIsDebugBuild, false, gpuDebugEnv);
  constexpr bool kVerboseMode = EngineRuntime::ShouldEnableGpuVerboseLogging(false);
#endif
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, kDebugMode);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VERBOSE_BOOLEAN, kVerboseMode);
  // Disable optional Vulkan features unused by the 2D renderer for broad Android driver compatibility.
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, false);
  SDL_GPUDevice* device = SDL_CreateGPUDeviceWithProperties(props);
  SDL_DestroyProperties(props);
  return device;
}

SDL_Renderer* TryCreateGpuRenderer(SDL_Window* window, SDL_GPUDevice*& outDevice, bool& outOwnsDevice, bool& outIsGpu) {
  SDL_GPUDevice* device = CreateCompatibleGpuDevice();
  if (device == nullptr) {
    return nullptr;
  }

  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, SDL_GPU_RENDERER);
  SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
  SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_GPU_DEVICE_POINTER, device);
  SDL_Renderer* renderer = SDL_CreateRendererWithProperties(props);
  SDL_DestroyProperties(props);

  if (renderer == nullptr) {
    SDL_DestroyGPUDevice(device);
    return nullptr;
  }

  outDevice = device;
  outOwnsDevice = true;
  outIsGpu = true;
  const char* driverName = SDL_GetGPUDeviceDriver(outDevice);
  Logger::Info(std::string("SDL GPU renderer initialized (driver: ") + (driverName ? driverName : "unknown") + ")");
  return renderer;
}

SDL_Renderer* CreateFallbackRenderer(SDL_Window* window, const bool headless, const RendererBackend backend) {
  if (!headless && backend == RendererBackend::AutoGpu) {
    Logger::Warn("SDL GPU renderer unavailable (" + std::string(SDL_GetError()) +
                 "); falling back to default 2D renderer.");
  }
  SDL_Renderer* renderer = SDL_CreateRenderer(window, (backend == RendererBackend::Software) ? "software" : nullptr);
  if (renderer == nullptr) {
    renderer = SDL_CreateRenderer(window, "software");
  }
  return renderer;
}
}  // namespace

#ifdef OCTARINE_WITH_IMGUI
#include "Debug/DebugTheme.h"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#endif

bool EngineRuntime::ShouldEnableGpuDebugMode(const bool isDebugBuild, const bool isShippedBuild,
                                             const std::string_view envOverride) noexcept {
  if (isShippedBuild) {
    return false;
  }
  if (envOverride == "1" || EqualsAsciiCaseInsensitive(envOverride, "true")) {
    return true;
  }
  if (envOverride == "0" || EqualsAsciiCaseInsensitive(envOverride, "false")) {
    return false;
  }
  return isDebugBuild;
}

#ifndef OCTARINE_SHIPPED
bool EngineRuntime::ParseGpuOffscreenSize(const std::string_view spec, int& outWidth, int& outHeight) noexcept {
  const size_t sep = spec.find_first_of("xX");
  if (sep == std::string_view::npos || sep == 0 || sep + 1 >= spec.size()) {
    return false;
  }
  std::string_view widthPart = spec;
  widthPart.remove_suffix(spec.size() - sep);
  std::string_view heightPart = spec;
  heightPart.remove_prefix(sep + 1);
  int parsedW = 0;
  int parsedH = 0;
  if (!ParseBoundedPositiveDim(widthPart, parsedW) || !ParseBoundedPositiveDim(heightPart, parsedH)) {
    return false;
  }
  outWidth = parsedW;
  outHeight = parsedH;
  return true;
}
#endif

bool EngineRuntime::InitSubsystems(const bool headless, [[maybe_unused]] const bool gpuOffscreen) {
  if (headless) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
  }
#ifndef OCTARINE_SHIPPED
  else if (gpuOffscreen) {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
  }
#endif

  constexpr auto SDL_INI = SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD;

  bool sdlOk = SDL_Init(SDL_INI);
#ifndef OCTARINE_SHIPPED
  if (!sdlOk && gpuOffscreen && SDL_GetHint(SDL_HINT_VIDEO_DRIVER) == nullptr) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    sdlOk = SDL_Init(SDL_INI);
    if (!sdlOk) {
      SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
      sdlOk = SDL_Init(SDL_INI);
    }
  }
#endif
  if (!sdlOk) {
    Logger::Error("SDL_Init Error: " + std::string(SDL_GetError()));
    return false;
  }
  sdl_initialized_ = true;

  if (!TTF_Init()) {
    Logger::Error("TTF_Init Error: " + std::string(SDL_GetError()));
    return false;
  }
  ttf_initialized_ = true;

  return true;
}

bool EngineRuntime::CreateWindow(const std::string& title, int width, int height, const bool headless,
                                 const bool resizable, const bool applyDefaultIcon, const RendererBackend backend,
                                 const std::function<void(SDL_Window*)>& beforeRendererCreate) {
  window_ = SDL_CreateWindow(title.c_str(), width, height, ComputeWindowFlags(headless, resizable));
  if (!window_) {
    Logger::Error("SDL_CreateWindow Error: " + std::string(SDL_GetError()));
    return false;
  }

  // Apply saved window placement/fullscreen mode BEFORE claiming the window with SDL_GPU,
  // so Vulkan creates its initial swapchain directly at fullscreen dimensions instead of
  // hitting SDL_SetGPUViewport's render-target mismatch assertion on frame 0.
  if (!headless && beforeRendererCreate) {
    beforeRendererCreate(window_);
    SDL_PumpEvents();
  }

  sdl_renderer_ = nullptr;
  gpu_device_ = nullptr;
  owns_gpu_device_ = false;
  is_gpu_renderer_ = false;
#ifndef OCTARINE_SHIPPED
  is_gpu_offscreen_ = false;
  offscreen_width_ = 0;
  offscreen_height_ = 0;
#endif

  if (!headless && backend == RendererBackend::AutoGpu) {
    sdl_renderer_ = TryCreateGpuRenderer(window_, gpu_device_, owns_gpu_device_, is_gpu_renderer_);
  }
  if (sdl_renderer_ == nullptr) {
    sdl_renderer_ = CreateFallbackRenderer(window_, headless, backend);
  }
  if (!sdl_renderer_) {
    Logger::Error("SDL_CreateRenderer Error: " + std::string(SDL_GetError()));
    SDL_DestroyWindow(window_);
    window_ = nullptr;
    return false;
  }

  if (!headless && applyDefaultIcon) {
    ApplyDefaultWindowIcon();
  }
  return true;
}

#ifndef OCTARINE_SHIPPED
bool EngineRuntime::CreateOffscreenGpuRenderer(const int width, const int height) {
  if (width <= 0 || height <= 0 || width > kMaxOffscreenGpuDim || height > kMaxOffscreenGpuDim) {
    Logger::Error("EngineRuntime::CreateOffscreenGpuRenderer: invalid dimensions " + std::to_string(width) + "x" +
                  std::to_string(height));
    return false;
  }

  window_ = nullptr;
  sdl_renderer_ = nullptr;
  gpu_device_ = nullptr;
  owns_gpu_device_ = false;
  is_gpu_renderer_ = false;
  is_gpu_offscreen_ = false;
  offscreen_width_ = 0;
  offscreen_height_ = 0;

  SDL_GPUDevice* device = CreateCompatibleGpuDevice();
  if (device == nullptr) {
    Logger::Error("EngineRuntime::CreateOffscreenGpuRenderer: SDL_CreateGPUDeviceWithProperties failed: " +
                  std::string(SDL_GetError()));
    return false;
  }

  SDL_Renderer* renderer = SDL_CreateGPURenderer(device, nullptr);
  if (renderer == nullptr) {
    Logger::Error("EngineRuntime::CreateOffscreenGpuRenderer: SDL_CreateGPURenderer failed: " +
                  std::string(SDL_GetError()));
    SDL_DestroyGPUDevice(device);
    return false;
  }

  gpu_device_ = device;
  sdl_renderer_ = renderer;
  owns_gpu_device_ = true;
  is_gpu_renderer_ = true;
  is_gpu_offscreen_ = true;
  offscreen_width_ = width;
  offscreen_height_ = height;
  const char* driverName = SDL_GetGPUDeviceDriver(gpu_device_);
  Logger::Info("SDL GPU offscreen renderer initialized (" + std::to_string(width) + "x" + std::to_string(height) +
               ", driver: " + std::string(driverName ? driverName : "unknown") + ")");
  return true;
}
#endif

bool EngineRuntime::ApplyDefaultWindowIcon() {
  return SetWindowIcon(octarine::icons::kOctarineIconPng, octarine::icons::kOctarineIconPngSize);
}

bool EngineRuntime::SetWindowIcon(const void* pngData, const size_t pngSize) {
  if (!window_ || !pngData || pngSize == 0) {
    return false;
  }

  SDL_IOStream* io = SDL_IOFromConstMem(pngData, pngSize);
  if (!io) {
    return false;
  }

  SDL_Surface* surface = IMG_Load_IO(io, true);
  if (!surface) {
    Logger::Warn("Failed to decode window icon PNG: " + std::string(SDL_GetError()));
    return false;
  }

  surface = DownscaleIconSurfaceIfNeeded(surface);
  const bool ok = SDL_SetWindowIcon(window_, surface);
  SDL_DestroySurface(surface);
  return ok;
}

#ifdef OCTARINE_WITH_IMGUI
void EngineRuntime::InitImGui(const char* iniPath) {
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  octarine::debug::ApplyOctarineTheme();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = iniPath;

  io.ConfigFlags = static_cast<ImGuiConfigFlags>(static_cast<unsigned int>(io.ConfigFlags) |
                                                 static_cast<unsigned int>(ImGuiConfigFlags_NavEnableKeyboard) |
                                                 static_cast<unsigned int>(ImGuiConfigFlags_NavEnableGamepad));

  ImGui_ImplSDL3_InitForSDLRenderer(window_, sdl_renderer_);
  ImGui_ImplSDLRenderer3_Init(sdl_renderer_);
}
#endif

void EngineRuntime::Shutdown() {
  if (sdl_renderer_) {
#ifdef OCTARINE_WITH_IMGUI
    if (ImGui::GetCurrentContext() != nullptr) {
      ImGui_ImplSDLRenderer3_Shutdown();
      ImGui_ImplSDL3_Shutdown();
      ImGui::DestroyContext();
    }
#endif
    SDL_DestroyRenderer(sdl_renderer_);
    sdl_renderer_ = nullptr;
  }

  // Caller-created GPU device passed via SDL_PROP_RENDERER_CREATE_GPU_DEVICE_POINTER outlives
  // SDL_DestroyRenderer and must be destroyed explicitly after it.
  if (owns_gpu_device_ && gpu_device_ != nullptr) {
    SDL_DestroyGPUDevice(gpu_device_);
  }
  gpu_device_ = nullptr;
  owns_gpu_device_ = false;
  is_gpu_renderer_ = false;
#ifndef OCTARINE_SHIPPED
  is_gpu_offscreen_ = false;
  offscreen_width_ = 0;
  offscreen_height_ = 0;
#endif

  if (window_) {
    SDL_DestroyWindow(window_);
    window_ = nullptr;
  }

  if (ttf_initialized_) {
    TTF_Quit();
    ttf_initialized_ = false;
  }

  if (sdl_initialized_) {
    SDL_Quit();
    sdl_initialized_ = false;
  }
}
