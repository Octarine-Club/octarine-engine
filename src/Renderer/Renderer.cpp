#include "Renderer/Renderer.h"

#include <SDL3_image/SDL_image.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#endif

#include "General/AngleUnit.h"
#include "General/Constants.h"
#include "General/Logger.h"
#include "General/MemoryReport.h"
#include "General/PerfUtils.h"
#include "General/Rotation2D.h"
#include "Renderer/MaterialRegistry.h"

namespace {
constexpr Uint8 kSceneClearGrey = 24;
constexpr Uint8 kWindowClearBlack = 0;
constexpr int kMaxRenderTargetDim = 8192;
constexpr float kHairlineScaleThreshold = 1.05F;
constexpr const char* kRendererMemoryProviderName = "renderer_render_targets";

struct RendererMemoryRegistry {
  std::mutex mutex{};
  std::vector<const Renderer*> instances{};
};

RendererMemoryRegistry& GetRendererMemoryRegistry() {
  static RendererMemoryRegistry registry{};
  return registry;
}

void CollectRendererMemoryEntries(std::vector<octarine::MemoryReportEntry>& outEntries) {
  auto& reg = GetRendererMemoryRegistry();
  const std::scoped_lock lock(reg.mutex);
  if (reg.instances.empty()) {
    return;
  }
  std::uint64_t totalBytes = 0ULL;
  std::size_t activeRenderers = 0U;
  for (const Renderer* inst : reg.instances) {
    if (inst == nullptr) {
      continue;
    }
    const std::uint64_t bytes = inst->GetEstimatedRenderTargetBytes();
    totalBytes += bytes;
    if (bytes > 0ULL) {
      ++activeRenderers;
    }
  }
  outEntries.push_back(octarine::MemoryReportEntry{
      kRendererMemoryProviderName,
      "engine_renderer",
      totalBytes,
      std::to_string(activeRenderers) + " active renderer(s)",
  });
}

[[nodiscard]] std::uint64_t ComputeRgba8SurfaceBytes(const int width, const int height) noexcept {
  constexpr std::uint64_t kBytesPerPixelRgba8 = 4ULL;
  if (width <= 0 || height <= 0) {
    return 0ULL;
  }
  return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * kBytesPerPixelRgba8;
}

void DestroyTrackedTexture(SDL_Texture*& tex, MaterialRegistry* materials) noexcept {
  if (tex == nullptr) {
    return;
  }
  if (materials != nullptr) {
    materials->InvalidateRawTexture(tex);
  }
  SDL_DestroyTexture(tex);
  tex = nullptr;
}

void QuerySoftwareBackbufferSize(SDL_Renderer* sdlRenderer, bool& outIsSoftware, int& outW, int& outH) noexcept {
  outW = 0;
  outH = 0;
  const char* rendererName = SDL_GetRendererName(sdlRenderer);
  outIsSoftware = (rendererName != nullptr && std::string_view(rendererName) == "software");
  if (!outIsSoftware) {
    return;
  }
  int w = 0;
  int h = 0;
  if (SDL_GetRenderOutputSize(sdlRenderer, &w, &h) && w > 0 && h > 0) {
    outW = w;
    outH = h;
  }
}

[[nodiscard]] int ResolveExpandIntegerScale(const int baseW, const int baseH, const int availW,
                                            const int availH) noexcept {
  int k = std::max(1, std::min(availW / baseW, availH / baseH));
  const int nextK = k + 1;
  const int nextW = availW / nextK;
  const int nextH = availH / nextK;
  constexpr float kMinAxisCoverageRatio = 0.80F;
  const bool oneAxisCoversBase = (nextW >= baseW) || (nextH >= baseH);
  const bool bothAxesNearBase = (static_cast<float>(nextW) >= static_cast<float>(baseW) * kMinAxisCoverageRatio) &&
                                (static_cast<float>(nextH) >= static_cast<float>(baseH) * kMinAxisCoverageRatio);
  if (oneAxisCoversBase && bothAxesNearBase) {
    k = nextK;
  }
  return k;
}

#ifndef OCTARINE_SHIPPED
bool ReadRendererEnvFlagNoexcept(const char* name) noexcept {
#ifdef _MSC_VER
  char buf[32]{};
  size_t len = 0;
  if (getenv_s(&len, buf, sizeof(buf), name) != 0 || len <= 1) {
    return false;
  }
  return Renderer::ParseAblationEnvFlag(std::string_view(buf, len - 1));
#else
  const char* env = std::getenv(name);
  return env != nullptr && Renderer::ParseAblationEnvFlag(std::string_view(env));
#endif
}

bool EqualsAsciiCaseInsensitive(const std::string_view a, const std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::optional<Renderer::PostProcessAblationFlags>& AblationOverrideStorage() noexcept {
  static std::optional<Renderer::PostProcessAblationFlags> overrideFlags{};
  return overrideFlags;
}
#endif

#ifdef OCTARINE_PROFILING
std::optional<bool>& GpuSyncPassesOverrideStorage() noexcept {
  static std::optional<bool> overrideEnabled{};
  return overrideEnabled;
}

void WaitGpuIdleForPass(SDL_Renderer* sdlRenderer, SDL_GPUDevice* gpuDev, const char* timerName) {
  if (gpuDev == nullptr || sdlRenderer == nullptr) {
    return;
  }
  PerfUtils::ScopedTimer gpuPassTimer(timerName);
  SDL_FlushRenderer(sdlRenderer);
  SDL_WaitForGPUIdle(gpuDev);
}

double ComputeIndexedTriangleArea(const SDL_Vertex* vertices, const int vertexCount, const int* indices,
                                  const int indexCount, const float scaleX, const float scaleY) noexcept {
  if (vertices == nullptr || indices == nullptr || vertexCount <= 0 || indexCount < 3) {
    return 0.0;
  }
  double area = 0.0;
  const double scaleArea = static_cast<double>(std::abs(scaleX)) * static_cast<double>(std::abs(scaleY));
  for (int i = 0; i + 2 < indexCount; i += 3) {
    const int i0 = indices[i];
    const int i1 = indices[i + 1];
    const int i2 = indices[i + 2];
    if (i0 < 0 || i0 >= vertexCount || i1 < 0 || i1 >= vertexCount || i2 < 0 || i2 >= vertexCount) {
      continue;
    }
    const auto& p0 = vertices[i0].position;
    const auto& p1 = vertices[i1].position;
    const auto& p2 = vertices[i2].position;
    const double cross = static_cast<double>(p1.x - p0.x) * static_cast<double>(p2.y - p0.y) -
                         static_cast<double>(p1.y - p0.y) * static_cast<double>(p2.x - p0.x);
    area += 0.5 * std::abs(cross);
  }
  return area * scaleArea;
}
#endif

#if defined(__APPLE__) && TARGET_OS_OSX
struct ScopedMacAutoreleasePool {
  void* pool = nullptr;

  ScopedMacAutoreleasePool() noexcept {
    Class poolClass = objc_getClass("NSAutoreleasePool");
    if (poolClass == nullptr) {
      return;
    }
    using MsgSendClass = void* (*)(Class, SEL);
    using MsgSendId = void* (*)(void*, SEL);
    void* allocated = reinterpret_cast<MsgSendClass>(objc_msgSend)(poolClass, sel_registerName("alloc"));
    if (allocated != nullptr) {
      pool = reinterpret_cast<MsgSendId>(objc_msgSend)(allocated, sel_registerName("init"));
    }
  }
  ScopedMacAutoreleasePool(const ScopedMacAutoreleasePool&) = delete;
  ScopedMacAutoreleasePool& operator=(const ScopedMacAutoreleasePool&) = delete;
  ScopedMacAutoreleasePool(ScopedMacAutoreleasePool&&) = delete;
  ScopedMacAutoreleasePool& operator=(ScopedMacAutoreleasePool&&) = delete;

  ~ScopedMacAutoreleasePool() noexcept {
    if (pool != nullptr) {
      using MsgSendVoid = void (*)(void*, SEL);
      reinterpret_cast<MsgSendVoid>(objc_msgSend)(pool, sel_registerName("drain"));
    }
  }
};

void* FindMetalLayerInView(void* rootView, Class metalLayerClass) {
  if (rootView == nullptr || metalLayerClass == nullptr) {
    return nullptr;
  }
  using MsgSendId = void* (*)(void*, SEL);
  using MsgSendBoolClass = BOOL (*)(void*, SEL, Class);
  using MsgSendUInt = unsigned long (*)(void*, SEL);
  using MsgSendIdAtIndex = void* (*)(void*, SEL, unsigned long);

  SEL layerSel = sel_registerName("layer");
  SEL isKindSel = sel_registerName("isKindOfClass:");
  SEL subviewsSel = sel_registerName("subviews");
  SEL countSel = sel_registerName("count");
  SEL objectAtIndexSel = sel_registerName("objectAtIndex:");

  constexpr std::size_t kMaxViewStack = 64U;
  constexpr std::size_t kMaxVisitedViews = 256U;
  std::array<void*, kMaxViewStack> stack{};
  stack[0] = rootView;
  std::size_t stackSize = 1U;
  std::size_t visited = 0U;

  while (stackSize > 0U && visited < kMaxVisitedViews) {
    void* view = stack[--stackSize];
    ++visited;
    if (void* layer = reinterpret_cast<MsgSendId>(objc_msgSend)(view, layerSel);
        layer != nullptr && reinterpret_cast<MsgSendBoolClass>(objc_msgSend)(layer, isKindSel, metalLayerClass) != NO) {
      return layer;
    }
    void* subviews = reinterpret_cast<MsgSendId>(objc_msgSend)(view, subviewsSel);
    if (subviews == nullptr) {
      continue;
    }
    const unsigned long count = reinterpret_cast<MsgSendUInt>(objc_msgSend)(subviews, countSel);
    for (unsigned long i = 0; i < count && stackSize < kMaxViewStack; ++i) {
      if (void* subview = reinterpret_cast<MsgSendIdAtIndex>(objc_msgSend)(subviews, objectAtIndexSel, i);
          subview != nullptr) {
        stack[stackSize++] = subview;
      }
    }
  }
  return nullptr;
}

void* FindMetalLayerForRenderer(SDL_Renderer* sdlRenderer) {
  if (sdlRenderer == nullptr) {
    return nullptr;
  }
  if (void* layer = SDL_GetRenderMetalLayer(sdlRenderer); layer != nullptr) {
    return layer;
  }
  // SDL3's SDL_GPU 2D renderer does not populate SDL_GetRenderMetalLayer; its CAMetalLayer
  // lives on the SDL metal subview attached under NSWindow.contentView.
  SDL_Window* window = SDL_GetRenderWindow(sdlRenderer);
  if (window == nullptr) {
    return nullptr;
  }
  const SDL_PropertiesID props = SDL_GetWindowProperties(window);
  void* nsWindow = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
  if (nsWindow == nullptr) {
    return nullptr;
  }
  Class metalLayerClass = objc_getClass("CAMetalLayer");
  if (metalLayerClass == nullptr) {
    return nullptr;
  }
  using MsgSendId = void* (*)(void*, SEL);
  void* contentView = reinterpret_cast<MsgSendId>(objc_msgSend)(nsWindow, sel_registerName("contentView"));
  return FindMetalLayerInView(contentView, metalLayerClass);
}

void ConfigureMacMetalLayerVSync(SDL_Renderer* sdlRenderer, const bool enabled) {
  const ScopedMacAutoreleasePool autoreleasePool;
  void* layer = FindMetalLayerForRenderer(sdlRenderer);
  if (layer == nullptr) {
    return;
  }
  // Disable direct WindowServer scanout compositing when VSync is off so WindowServer does not
  // pin two of the three CAMetalLayer drawables across display refresh intervals on lower-Hz monitors.
  SEL setCompositingSel = sel_registerName("setAllowsDisplayCompositing:");
  using MsgSendResponds = BOOL (*)(void*, SEL, SEL);
  if (reinterpret_cast<MsgSendResponds>(objc_msgSend)(layer, sel_registerName("respondsToSelector:"),
                                                      setCompositingSel) == NO) {
    return;
  }
  using MsgSendVoidBool = void (*)(void*, SEL, BOOL);
  reinterpret_cast<MsgSendVoidBool>(objc_msgSend)(layer, setCompositingSel, enabled ? YES : NO);
}
#endif

bool HasPngExtension(std::string_view path) {
  constexpr std::string_view kPngExt = ".png";
  if (path.size() < kPngExt.size()) return false;
  const std::string_view tail = path.substr(path.size() - kPngExt.size());
  for (std::size_t i = 0; i < kPngExt.size(); ++i) {
    if (static_cast<char>(std::tolower(static_cast<unsigned char>(tail[i]))) != kPngExt[i]) {
      return false;
    }
  }
  return true;
}
}  // namespace

Renderer::Renderer() {
  {
    auto& reg = GetRendererMemoryRegistry();
    const std::scoped_lock lock(reg.mutex);
    reg.instances.push_back(this);
  }
  octarine::MemoryReport::RegisterProvider(kRendererMemoryProviderName, CollectRendererMemoryEntries);
}

Renderer::~Renderer() {
  try {
    bool becameEmpty = false;
    {
      auto& reg = GetRendererMemoryRegistry();
      const std::scoped_lock lock(reg.mutex);
      std::erase(reg.instances, this);
      becameEmpty = reg.instances.empty();
    }
    if (becameEmpty) {
      octarine::MemoryReport::UnregisterProvider(kRendererMemoryProviderName);
    }
  } catch (...) {
    static_cast<void>(std::fputs("Renderer::~Renderer: failed to unregister memory provider\n", stderr));
  }
}

std::uint64_t Renderer::GetEstimatedRenderTargetBytes() const noexcept {
  std::uint64_t total = 0ULL;
  const std::uint64_t sceneBytes = ComputeRgba8SurfaceBytes(target_width_, target_height_);
  if (scene_texture_ != nullptr) {
    total += sceneBytes;
  }
  if (post_scene_texture_ != nullptr) {
    total += sceneBytes;
  }
  const std::uint64_t bloomBytes = ComputeRgba8SurfaceBytes(bloom_width_, bloom_height_);
  if (bloom_tex_a_ != nullptr) {
    total += bloomBytes;
  }
  if (bloom_tex_b_ != nullptr) {
    total += bloomBytes;
  }
  if (is_software_renderer_) {
    total += ComputeRgba8SurfaceBytes(software_backbuffer_width_, software_backbuffer_height_);
  }
  return total;
}

bool Renderer::CreateScene(SDL_Renderer* sdlRenderer, const int width, const int height) {
  if (sdlRenderer == nullptr) return false;
  logical_width_ = std::max(1, width);
  logical_height_ = std::max(1, height);
  DestroyScene();
  return EnsureSceneTargetSize(sdlRenderer, logical_width_, logical_height_);
}

bool Renderer::EnsureSceneTargetSize(SDL_Renderer* sdlRenderer, const int targetPixelW, const int targetPixelH) {
  if (sdlRenderer == nullptr) return false;
  const int clampedW = std::clamp(targetPixelW, 1, kMaxRenderTargetDim);
  const int clampedH = std::clamp(targetPixelH, 1, kMaxRenderTargetDim);
  if (scene_texture_ != nullptr && clampedW == target_width_ && clampedH == target_height_) {
    if (is_software_renderer_) {
      QuerySoftwareBackbufferSize(sdlRenderer, is_software_renderer_, software_backbuffer_width_,
                                  software_backbuffer_height_);
    }
    return true;
  }
  SDL_Texture* newTex =
      SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, clampedW, clampedH);
  if (newTex == nullptr) {
    Logger::Error("Renderer::EnsureSceneTargetSize SDL_CreateTexture failed: " + std::string(SDL_GetError()));
    return scene_texture_ != nullptr;
  }
  SDL_SetTextureScaleMode(newTex, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(newTex, SDL_BLENDMODE_NONE);
  DestroyTrackedTexture(scene_texture_, material_registry_);
  DestroyTrackedTexture(post_scene_texture_, material_registry_);
  DestroyBloomTargets();
  scene_texture_ = newTex;
  target_width_ = clampedW;
  target_height_ = clampedH;
  QuerySoftwareBackbufferSize(sdlRenderer, is_software_renderer_, software_backbuffer_width_,
                              software_backbuffer_height_);
  render_scale_x_ = logical_width_ > 0 ? static_cast<float>(target_width_) / static_cast<float>(logical_width_) : 1.0F;
  render_scale_y_ =
      logical_height_ > 0 ? static_cast<float>(target_height_) / static_cast<float>(logical_height_) : 1.0F;
  return true;
}

void Renderer::SetLogicalSize(const int logicalW, const int logicalH) {
  logical_width_ = std::max(1, logicalW);
  logical_height_ = std::max(1, logicalH);
  render_scale_x_ = (target_width_ > 0 && logical_width_ > 0)
                        ? static_cast<float>(target_width_) / static_cast<float>(logical_width_)
                        : 1.0F;
  render_scale_y_ = (target_height_ > 0 && logical_height_ > 0)
                        ? static_cast<float>(target_height_) / static_cast<float>(logical_height_)
                        : 1.0F;
}

void Renderer::DestroyBloomTargets() const noexcept {
  if (bloom_tex_a_ != nullptr) {
    if (material_registry_ != nullptr) material_registry_->InvalidateRawTexture(bloom_tex_a_);
    SDL_DestroyTexture(bloom_tex_a_);
    bloom_tex_a_ = nullptr;
  }
  if (bloom_gpu_device_ != nullptr && bloom_gpu_tex_a_ != nullptr) {
    SDL_ReleaseGPUTexture(bloom_gpu_device_, bloom_gpu_tex_a_);
    bloom_gpu_tex_a_ = nullptr;
  }
  if (bloom_tex_b_ != nullptr) {
    if (material_registry_ != nullptr) material_registry_->InvalidateRawTexture(bloom_tex_b_);
    SDL_DestroyTexture(bloom_tex_b_);
    bloom_tex_b_ = nullptr;
  }
  if (bloom_gpu_device_ != nullptr && bloom_gpu_tex_b_ != nullptr) {
    SDL_ReleaseGPUTexture(bloom_gpu_device_, bloom_gpu_tex_b_);
    bloom_gpu_tex_b_ = nullptr;
  }
  bloom_gpu_device_ = nullptr;
  bloom_width_ = 0;
  bloom_height_ = 0;
}

void Renderer::DestroyScene() {
  DestroyBloomTargets();
  DestroyTrackedTexture(scene_texture_, material_registry_);
  DestroyTrackedTexture(post_scene_texture_, material_registry_);
  DestroyTrackedTexture(black_texture_, material_registry_);
  if (white_texture_ != nullptr) {
    SDL_DestroyTexture(white_texture_);
    white_texture_ = nullptr;
  }
  target_width_ = 0;
  target_height_ = 0;
  software_backbuffer_width_ = 0;
  software_backbuffer_height_ = 0;
  is_software_renderer_ = false;
  render_scale_x_ = 1.0F;
  render_scale_y_ = 1.0F;
}

namespace {
SDL_Texture* CreateBloomTargetTexture(SDL_Renderer* sdlRenderer, SDL_GPUDevice* gpuDev, const int wantW,
                                      const int wantH, SDL_GPUTexture*& outGpuTex) {
  outGpuTex = nullptr;
  SDL_Texture* tex = nullptr;
  if (gpuDev != nullptr) {
    SDL_GPUTextureCreateInfo gi{};
    gi.type = SDL_GPU_TEXTURETYPE_2D;
    gi.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    gi.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    gi.width = static_cast<Uint32>(wantW);
    gi.height = static_cast<Uint32>(wantH);
    gi.layer_count_or_depth = 1U;
    gi.num_levels = 1U;
    gi.sample_count = SDL_GPU_SAMPLECOUNT_1;
    outGpuTex = SDL_CreateGPUTexture(gpuDev, &gi);
    if (outGpuTex != nullptr) {
      SDL_PropertiesID props = SDL_CreateProperties();
      SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, outGpuTex);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_RGBA32);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_TARGET);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, wantW);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, wantH);
      tex = SDL_CreateTextureWithProperties(sdlRenderer, props);
      SDL_DestroyProperties(props);
    }
  }
  if (tex == nullptr) {
    if (outGpuTex != nullptr && gpuDev != nullptr) {
      SDL_ReleaseGPUTexture(gpuDev, outGpuTex);
      outGpuTex = nullptr;
    }
    tex = SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, wantW, wantH);
  }
  if (tex != nullptr) {
    SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
  }
  return tex;
}
}  // namespace

bool Renderer::EnsureBloomTargets(SDL_Renderer* sdlRenderer, const float resolutionScale) const {
  if (sdlRenderer == nullptr || target_width_ <= 0 || target_height_ <= 0) return false;
  const float scale = MaterialRegistry::SanitizeBloomScale(resolutionScale);
  const int wantW = std::max(1, static_cast<int>(std::lround(static_cast<float>(target_width_) * scale)));
  const int wantH = std::max(1, static_cast<int>(std::lround(static_cast<float>(target_height_) * scale)));
  if (bloom_tex_a_ != nullptr && bloom_tex_b_ != nullptr && bloom_width_ == wantW && bloom_height_ == wantH) {
    return true;
  }
  DestroyBloomTargets();
  SDL_GPUDevice* gpuDev = SDL_GetGPURendererDevice(sdlRenderer);
  bloom_gpu_device_ = gpuDev;
  bloom_tex_a_ = CreateBloomTargetTexture(sdlRenderer, gpuDev, wantW, wantH, bloom_gpu_tex_a_);
  bloom_tex_b_ = CreateBloomTargetTexture(sdlRenderer, gpuDev, wantW, wantH, bloom_gpu_tex_b_);
  if (bloom_tex_a_ == nullptr || bloom_tex_b_ == nullptr) {
    Logger::Error("Renderer::EnsureBloomTargets SDL_CreateTexture failed: " + std::string(SDL_GetError()));
    DestroyBloomTargets();
    return false;
  }
  bloom_width_ = wantW;
  bloom_height_ = wantH;
  return true;
}

#ifndef OCTARINE_SHIPPED
bool Renderer::ParseAblationEnvFlag(const std::string_view value) noexcept {
  return value == "1" || EqualsAsciiCaseInsensitive(value, "true") || EqualsAsciiCaseInsensitive(value, "yes") ||
         EqualsAsciiCaseInsensitive(value, "on");
}

Renderer::PostProcessAblationFlags Renderer::ParsePostProcessAblations(
    const std::string_view disableBloomEnv, const std::string_view disableWorldPostEnv,
    const std::string_view disableAccessPostEnv) noexcept {
  PostProcessAblationFlags flags{};
  flags.disableBloom = ParseAblationEnvFlag(disableBloomEnv);
  flags.disableWorldPost = ParseAblationEnvFlag(disableWorldPostEnv);
  flags.disableAccessPost = ParseAblationEnvFlag(disableAccessPostEnv);
  return flags;
}

Renderer::PostProcessAblationFlags Renderer::GetPostProcessAblations() noexcept {
  if (const auto& overrideFlags = AblationOverrideStorage(); overrideFlags.has_value()) {
    return *overrideFlags;
  }
  static const PostProcessAblationFlags kCached = []() noexcept {
    PostProcessAblationFlags flags{};
    flags.disableBloom = ReadRendererEnvFlagNoexcept("OCTARINE_DISABLE_BLOOM");
    flags.disableWorldPost = ReadRendererEnvFlagNoexcept("OCTARINE_DISABLE_WORLD_POST");
    flags.disableAccessPost = ReadRendererEnvFlagNoexcept("OCTARINE_DISABLE_ACCESS_POST");
    return flags;
  }();
  return kCached;
}

void Renderer::SetPostProcessAblationsOverrideForTest(
    const std::optional<PostProcessAblationFlags> overrideFlags) noexcept {
  AblationOverrideStorage() = overrideFlags;
}
#endif

#ifdef OCTARINE_PROFILING
bool Renderer::IsGpuSyncPassesEnabled() noexcept {
  if (const auto& overrideEnabled = GpuSyncPassesOverrideStorage(); overrideEnabled.has_value()) {
    return *overrideEnabled;
  }
#ifndef OCTARINE_SHIPPED
  static const bool kCached = ReadRendererEnvFlagNoexcept("OCTARINE_GPU_SYNC_PASSES");
  return kCached;
#else
  return false;
#endif
}

void Renderer::SetGpuSyncPassesOverrideForTest(const std::optional<bool> overrideEnabled) noexcept {
  GpuSyncPassesOverrideStorage() = overrideEnabled;
}
#endif

bool Renderer::RunBloomPass(SDL_Renderer* sdlRenderer, const bool skipComposite) const {
#ifndef OCTARINE_SHIPPED
  if (GetPostProcessAblations().disableBloom) {
    return false;
  }
#endif
  if (sdlRenderer == nullptr || scene_texture_ == nullptr || material_registry_ == nullptr ||
      !material_registry_->IsGpuSupported() || !material_registry_->IsBloomConfigured()) {
    return false;
  }
  const auto& cfg = material_registry_->GetBloomConfig();
  if (!skipComposite && cfg.compositeMat == MaterialRegistry::kDefaultMaterialId) {
    return false;
  }
  if (!EnsureBloomTargets(sdlRenderer, cfg.resolutionScale)) {
    return false;
  }

  auto runPass = [&](SDL_Texture* src, SDL_Texture* dst, const std::uint8_t matId) {
    SDL_SetRenderTarget(sdlRenderer, dst);
    SDL_SetRenderDrawColor(sdlRenderer, 0, 0, 0, Constants::kUint8Max);
    SDL_RenderClear(sdlRenderer);
    material_registry_->BindMaterial(sdlRenderer, matId);
    SDL_RenderTexture(sdlRenderer, src, nullptr, nullptr);
    material_registry_->ResetMaterial(sdlRenderer);
#ifdef OCTARINE_PROFILING
    ++frame_stats_.rtSwitches;
    ++frame_stats_.rtClears;
    ++frame_stats_.sdlDrawTexture;
    ++frame_stats_.fullscreenPasses;
    frame_stats_.coveredPixels += static_cast<double>(bloom_width_) * static_cast<double>(bloom_height_);
#endif
  };

  SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
  runPass(scene_texture_, bloom_tex_a_, cfg.extractMat);
  runPass(bloom_tex_a_, bloom_tex_b_, cfg.blurHMat);
  runPass(bloom_tex_b_, bloom_tex_a_, cfg.blurVMat);
  if (skipComposite) {
    return true;
  }
  material_registry_->SetMaterialRawTexture(cfg.compositeMat, 0U, bloom_tex_a_, SDL_SCALEMODE_LINEAR);
  if (!ApplyFullscreenPass(sdlRenderer, cfg.compositeMat)) {
    SDL_SetRenderTarget(sdlRenderer, scene_texture_);
#ifdef OCTARINE_PROFILING
    ++frame_stats_.rtSwitches;
#endif
    SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
    return false;
  }
  return true;
}

void Renderer::BindFusedBloomTexture(SDL_Renderer* sdlRenderer, const std::uint8_t worldMat,
                                     const bool bloomProduced) const {
  const auto& cfg = material_registry_->GetBloomConfig();
  SDL_Texture* bloomTex = bloomProduced ? bloom_tex_a_ : EnsureBlackTexture(sdlRenderer);
  if (bloomTex != nullptr) {
    material_registry_->SetMaterialRawTexture(worldMat, cfg.worldPostBloomSlot, bloomTex, SDL_SCALEMODE_LINEAR);
  } else {
    material_registry_->ClearMaterialTexture(worldMat, cfg.worldPostBloomSlot);
  }
}

void Renderer::ExecuteWorldPostPass(SDL_Renderer* sdlRenderer, const std::uint8_t worldMat, const bool fuseBloom,
                                    const bool bloomProduced) const {
  if (fuseBloom) {
    BindFusedBloomTexture(sdlRenderer, worldMat, bloomProduced);
  }
  if (!ApplyFullscreenPass(sdlRenderer, worldMat) && fuseBloom && bloomProduced) {
    SDL_SetRenderTarget(sdlRenderer, scene_texture_);
#ifdef OCTARINE_PROFILING
    ++frame_stats_.rtSwitches;
#endif
  }
}

void Renderer::RunWorldPostPasses(SDL_Renderer* sdlRenderer, const bool runBloom, const bool runWorldPost) const {
  if (sdlRenderer == nullptr || scene_texture_ == nullptr || material_registry_ == nullptr ||
      !material_registry_->IsGpuSupported()) {
    return;
  }
#ifndef OCTARINE_SHIPPED
  const auto ablations = GetPostProcessAblations();
  const bool doBloom = runBloom && !ablations.disableBloom;
  const bool doWorldPost = runWorldPost && !ablations.disableWorldPost;
#else
  const bool doBloom = runBloom;
  const bool doWorldPost = runWorldPost;
#endif
  const std::uint8_t worldMat = doWorldPost ? material_registry_->GetWorldPostProcessMaterial() : 0U;
  const bool fuseBloom = (worldMat != 0U) && material_registry_->IsBloomFusedWithWorldPost();
#ifdef OCTARINE_PROFILING
  SDL_GPUDevice* syncGpuDev = IsGpuSyncPassesEnabled() ? SDL_GetGPURendererDevice(sdlRenderer) : nullptr;
  if (doBloom || worldMat != 0U) {
    WaitGpuIdleForPass(sdlRenderer, syncGpuDev, "Render: GpuWaitWorld");
  }
#endif
  bool bloomProduced = false;
  if (doBloom) {
    bloomProduced = RunBloomPass(sdlRenderer, fuseBloom);
#ifdef OCTARINE_PROFILING
    WaitGpuIdleForPass(sdlRenderer, syncGpuDev, "Render: GpuWaitBloom");
#endif
  }
  if (worldMat != 0U) {
    ExecuteWorldPostPass(sdlRenderer, worldMat, fuseBloom, bloomProduced);
#ifdef OCTARINE_PROFILING
    WaitGpuIdleForPass(sdlRenderer, syncGpuDev, "Render: GpuWaitWorldPost");
#endif
  }
  material_registry_->ResetMaterial(sdlRenderer);
  SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
}

bool Renderer::EnsurePostSceneTexture(SDL_Renderer* sdlRenderer) const {
  if (sdlRenderer == nullptr || target_width_ <= 0 || target_height_ <= 0) return false;
  if (post_scene_texture_ != nullptr) return true;
  SDL_Texture* tex =
      SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, target_width_, target_height_);
  if (tex == nullptr) {
    Logger::Error("Renderer::EnsurePostSceneTexture SDL_CreateTexture failed: " + std::string(SDL_GetError()));
    return false;
  }
  SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
  post_scene_texture_ = tex;
  return true;
}

SDL_Texture* Renderer::EnsureWhiteTexture(SDL_Renderer* sdlRenderer) const {
  if (white_texture_ != nullptr || sdlRenderer == nullptr) return white_texture_;
  SDL_Texture* tex = SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STATIC, 1, 1);
  if (tex == nullptr) {
    Logger::Error("Renderer::EnsureWhiteTexture SDL_CreateTexture failed: " + std::string(SDL_GetError()));
    return nullptr;
  }
  constexpr std::uint32_t kOpaqueWhite = 0xFFFFFFFFU;
  SDL_UpdateTexture(tex, nullptr, &kOpaqueWhite, sizeof(kOpaqueWhite));
  SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
  white_texture_ = tex;
  return white_texture_;
}

SDL_Texture* Renderer::EnsureBlackTexture(SDL_Renderer* sdlRenderer) const {
  if (black_texture_ != nullptr || sdlRenderer == nullptr) return black_texture_;
  SDL_Texture* tex = SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, 1, 1);
  if (tex == nullptr) {
    Logger::Error("Renderer::EnsureBlackTexture SDL_CreateTexture failed: " + std::string(SDL_GetError()));
    return nullptr;
  }
  constexpr std::array<std::uint8_t, 4> kOpaqueBlack{0U, 0U, 0U, Constants::kUint8Max};
  SDL_UpdateTexture(tex, nullptr, kOpaqueBlack.data(), static_cast<int>(kOpaqueBlack.size()));
  SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
  black_texture_ = tex;
  return black_texture_;
}

bool Renderer::ApplyFullscreenPass(SDL_Renderer* sdlRenderer, const std::uint8_t materialId) const {
  if (sdlRenderer == nullptr || scene_texture_ == nullptr || material_registry_ == nullptr || materialId == 0) {
    return false;
  }
  if (!EnsurePostSceneTexture(sdlRenderer)) {
    return false;
  }
  SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
  SDL_SetRenderTarget(sdlRenderer, post_scene_texture_);
  SDL_SetRenderDrawColor(sdlRenderer, kSceneClearGrey, kSceneClearGrey, kSceneClearGrey, Constants::kUint8Max);
  SDL_RenderClear(sdlRenderer);

  material_registry_->BindMaterial(sdlRenderer, materialId);
  SDL_RenderTexture(sdlRenderer, scene_texture_, nullptr, nullptr);
  material_registry_->ResetMaterial(sdlRenderer);

  // Ping-pong: post_scene_texture_ is already bound as the active render target with the pass output.
  std::swap(scene_texture_, post_scene_texture_);
  SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.rtSwitches;
  ++frame_stats_.rtClears;
  ++frame_stats_.sdlDrawTexture;
  ++frame_stats_.fullscreenPasses;
  frame_stats_.coveredPixels += static_cast<double>(target_width_) * static_cast<double>(target_height_);
#endif
  return true;
}

void Renderer::BeginScene(SDL_Renderer* sdlRenderer) const {
#ifdef OCTARINE_PROFILING
  frame_stats_.Reset();
#endif
  SDL_SetRenderTarget(sdlRenderer, scene_texture_);
  SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
  SDL_SetRenderDrawColor(sdlRenderer, kSceneClearGrey, kSceneClearGrey, kSceneClearGrey, Constants::kUint8Max);
  SDL_RenderClear(sdlRenderer);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.rtSwitches;
  ++frame_stats_.rtClears;
#endif
}

void Renderer::EndScene(SDL_Renderer* sdlRenderer, const bool clearBackbuffer) const {
  SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
  SDL_SetRenderTarget(sdlRenderer, nullptr);
  SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.rtSwitches;
#endif
  if (clearBackbuffer) {
    SDL_SetRenderDrawColor(sdlRenderer, kWindowClearBlack, kWindowClearBlack, kWindowClearBlack, Constants::kUint8Max);
    SDL_RenderClear(sdlRenderer);
#ifdef OCTARINE_PROFILING
    ++frame_stats_.rtClears;
#endif
  }
}

void Renderer::CompositeSceneToWindow(SDL_Renderer* sdlRenderer, const SDL_FRect* destRect) const {
  if (scene_texture_ == nullptr) return;
  std::uint8_t postMat = (material_registry_ != nullptr) ? material_registry_->GetPostProcessMaterial() : 0U;
#ifndef OCTARINE_SHIPPED
  if (GetPostProcessAblations().disableAccessPost) {
    postMat = 0U;
  }
#endif
  if (postMat != 0U) {
    material_registry_->BindMaterial(sdlRenderer, postMat);
    SDL_RenderTexture(sdlRenderer, scene_texture_, nullptr, destRect);
    material_registry_->ResetMaterial(sdlRenderer);
  } else {
    SDL_RenderTexture(sdlRenderer, scene_texture_, nullptr, destRect);
  }
#ifdef OCTARINE_PROFILING
  ++frame_stats_.sdlDrawTexture;
  ++frame_stats_.fullscreenPasses;
  const double area = (destRect != nullptr)
                          ? (static_cast<double>(std::abs(destRect->w)) * static_cast<double>(std::abs(destRect->h)))
                          : (static_cast<double>(target_width_) * static_cast<double>(target_height_));
  frame_stats_.coveredPixels += area;
#endif
}

#ifndef OCTARINE_SHIPPED
bool Renderer::CompositeSceneOffscreen(SDL_Renderer* sdlRenderer) const {
  if (sdlRenderer == nullptr || scene_texture_ == nullptr) {
    return false;
  }
  std::uint8_t postMat = (material_registry_ != nullptr) ? material_registry_->GetPostProcessMaterial() : 0U;
  if (GetPostProcessAblations().disableAccessPost) {
    postMat = 0U;
  }
  if (postMat == 0U || !EnsurePostSceneTexture(sdlRenderer)) {
    return false;
  }
  SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
  SDL_SetRenderTarget(sdlRenderer, post_scene_texture_);
  SDL_SetRenderDrawColor(sdlRenderer, kWindowClearBlack, kWindowClearBlack, kWindowClearBlack, Constants::kUint8Max);
  SDL_RenderClear(sdlRenderer);
  material_registry_->BindMaterial(sdlRenderer, postMat);
  SDL_RenderTexture(sdlRenderer, scene_texture_, nullptr, nullptr);
  material_registry_->ResetMaterial(sdlRenderer);
  SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.rtSwitches;
  ++frame_stats_.rtClears;
  ++frame_stats_.sdlDrawTexture;
  ++frame_stats_.fullscreenPasses;
  frame_stats_.coveredPixels += static_cast<double>(target_width_) * static_cast<double>(target_height_);
#endif
  return true;
}
#endif

SDL_FRect Renderer::ComputeCompositeRect(const int sceneW, const int sceneH, const int windowW, const int windowH,
                                         const PresentationMode mode) {
  if (windowW <= 0 || windowH <= 0) {
    return {0.0F, 0.0F, static_cast<float>(std::max(0, sceneW)), static_cast<float>(std::max(0, sceneH))};
  }
  if (sceneW <= 0 || sceneH <= 0 || mode == PresentationMode::Stretch) {
    return {0.0F, 0.0F, static_cast<float>(windowW), static_cast<float>(windowH)};
  }

  if ((mode == PresentationMode::IntegerScale || mode == PresentationMode::Expand) && windowW >= sceneW &&
      windowH >= sceneH) {
    const int scale = std::max(1, std::min(windowW / sceneW, windowH / sceneH));
    const auto w = static_cast<float>(sceneW * scale);
    const auto h = static_cast<float>(sceneH * scale);
    const float x = std::round((static_cast<float>(windowW) - w) * 0.5F);
    const float y = std::round((static_cast<float>(windowH) - h) * 0.5F);
    return {x, y, w, h};
  }

  const float scaleX = static_cast<float>(windowW) / static_cast<float>(sceneW);
  const float scaleY = static_cast<float>(windowH) / static_cast<float>(sceneH);
  const float scale = std::min(scaleX, scaleY);
  const auto w = static_cast<float>(std::max(1, static_cast<int>(std::lround(static_cast<float>(sceneW) * scale))));
  const auto h = static_cast<float>(std::max(1, static_cast<int>(std::lround(static_cast<float>(sceneH) * scale))));
  const float x = std::round((static_cast<float>(windowW) - w) * 0.5F);
  const float y = std::round((static_cast<float>(windowH) - h) * 0.5F);
  return {x, y, w, h};
}

std::pair<float, float> Renderer::ComputeCompositeSize(const int logicalW, const int logicalH,
                                                       SDL_Renderer* sdlRenderer, const PresentationMode mode) {
  const int safeW = std::max(1, logicalW);
  const int safeH = std::max(1, logicalH);
  if (sdlRenderer != nullptr) {
    int outPixelW = 0;
    int outPixelH = 0;
    if (SDL_GetRenderOutputSize(sdlRenderer, &outPixelW, &outPixelH) && outPixelW > 0 && outPixelH > 0) {
      const SDL_FRect composite = ComputeCompositeRect(safeW, safeH, outPixelW, outPixelH, mode);
      return {std::max(1.0F, static_cast<float>(std::lround(composite.w))),
              std::max(1.0F, static_cast<float>(std::lround(composite.h)))};
    }
  }
  return {static_cast<float>(safeW), static_cast<float>(safeH)};
}

namespace {
inline int RoundToEven(const float v) {
  const int n = static_cast<int>(std::lround(v));
  return (n % 2 != 0) ? (n + 1) : n;
}
}  // namespace

std::pair<int, int> Renderer::ComputeLogicalSceneSize(const int baseW, const int baseH, const int windowW,
                                                      const int windowH, const PresentationMode mode,
                                                      const float minAspect, const float maxAspect) {
  if (baseW <= 0 || baseH <= 0) {
    return {std::max(1, baseW), std::max(1, baseH)};
  }
  if (mode != PresentationMode::Expand || windowW <= 0 || windowH <= 0) {
    return {baseW, baseH};
  }

  float targetAspect = static_cast<float>(windowW) / static_cast<float>(windowH);
  int availW = windowW;
  int availH = windowH;
  if (minAspect > 0.0F && targetAspect < minAspect) {
    targetAspect = minAspect;
    availH = std::clamp(static_cast<int>(std::lround(static_cast<float>(windowW) / minAspect)), 1, windowH);
  }
  if (maxAspect > 0.0F && targetAspect > maxAspect) {
    targetAspect = maxAspect;
    availW = std::clamp(static_cast<int>(std::lround(static_cast<float>(windowH) * maxAspect)), 1, windowW);
  }

  if (availW >= baseW && availH >= baseH) {
    const int k = ResolveExpandIntegerScale(baseW, baseH, availW, availH);
    return {std::max(1, availW / k), std::max(1, availH / k)};
  }

  const float baseAspect = static_cast<float>(baseW) / static_cast<float>(baseH);
  int logicalW = baseW;
  int logicalH = baseH;
  if (targetAspect >= baseAspect) {
    logicalH = baseH;
    logicalW = RoundToEven(static_cast<float>(baseH) * targetAspect);
  } else {
    logicalW = baseW;
    logicalH = RoundToEven(static_cast<float>(baseW) / targetAspect);
  }
  return {std::max(1, logicalW), std::max(1, logicalH)};
}

std::pair<int, int> Renderer::ComputeSceneTargetSize(const int logicalW, const int logicalH,
                                                     const SDL_FRect& compositeRect,
                                                     const PresentationMode mode) noexcept {
  const int compW = std::max(1, static_cast<int>(std::lround(compositeRect.w)));
  const int compH = std::max(1, static_cast<int>(std::lround(compositeRect.h)));
  if (mode == PresentationMode::Expand) {
    const int safeLogicalW = std::max(1, logicalW);
    const int safeLogicalH = std::max(1, logicalH);
    return {std::min(compW, safeLogicalW), std::min(compH, safeLogicalH)};
  }
  return {compW, compH};
}

void Renderer::Present(SDL_Renderer* sdlRenderer) const { SDL_RenderPresent(sdlRenderer); }

void Renderer::ApplyVSync(SDL_Renderer* sdlRenderer, const bool enabled) {
  if (sdlRenderer == nullptr) return;
  SDL_SetRenderVSync(sdlRenderer, enabled ? 1 : 0);
#if defined(__APPLE__) && TARGET_OS_OSX
  ConfigureMacMetalLayerVSync(sdlRenderer, enabled);
#endif
}

bool Renderer::CaptureScene(SDL_Renderer* sdlRenderer, const std::string& path) const {
  if (scene_texture_ == nullptr) {
    Logger::Error("Renderer::CaptureScene: no scene texture to capture");
    return false;
  }
  SDL_Texture* readTarget = scene_texture_;
  std::uint8_t postMat = (material_registry_ != nullptr) ? material_registry_->GetPostProcessMaterial() : 0U;
#ifndef OCTARINE_SHIPPED
  if (GetPostProcessAblations().disableAccessPost) {
    postMat = 0U;
  }
#endif
  if (postMat != 0U && EnsurePostSceneTexture(sdlRenderer)) {
    SDL_SetRenderScale(sdlRenderer, 1.0F, 1.0F);
    SDL_SetRenderTarget(sdlRenderer, post_scene_texture_);
    SDL_SetRenderDrawColor(sdlRenderer, kSceneClearGrey, kSceneClearGrey, kSceneClearGrey, Constants::kUint8Max);
    SDL_RenderClear(sdlRenderer);
    material_registry_->BindMaterial(sdlRenderer, postMat);
    SDL_RenderTexture(sdlRenderer, scene_texture_, nullptr, nullptr);
    material_registry_->ResetMaterial(sdlRenderer);
    readTarget = post_scene_texture_;
  } else {
    SDL_SetRenderTarget(sdlRenderer, readTarget);
  }
  SDL_Surface* surface = SDL_RenderReadPixels(sdlRenderer, nullptr);
  SDL_SetRenderTarget(sdlRenderer, nullptr);
  if (surface == nullptr) {
    Logger::Error("Renderer::CaptureScene SDL_RenderReadPixels failed: " + std::string(SDL_GetError()));
    return false;
  }
  const bool isPng = HasPngExtension(path);
  const bool ok = isPng ? IMG_SavePNG(surface, path.c_str()) : SDL_SaveBMP(surface, path.c_str());
  if (!ok) {
    Logger::Error(std::string("Renderer::CaptureScene ") + (isPng ? "IMG_SavePNG" : "SDL_SaveBMP") +
                  " failed: " + std::string(SDL_GetError()));
  }
  SDL_DestroySurface(surface);
  return ok;
}

namespace {

// 4-way set-associative texture state cache (16 sets x 4 ways = 64 active textures) so multi-atlas
// scenes avoid linear scans and premature clock eviction thrashing.
struct DrawStateCache {
  struct TexEntry {
    SDL_Texture* tex = nullptr;
    Uint8 r = 255;
    Uint8 g = 255;
    Uint8 b = 255;
    Uint8 a = 255;
    SDL_BlendMode blend = SDL_BLENDMODE_INVALID;
  };

  static constexpr size_t kNumSets = 16;
  static constexpr size_t kWaysPerSet = 4;
  static constexpr size_t kMaxTexCache = kNumSets * kWaysPerSet;
  static_assert(kMaxTexCache == 64);

  struct CacheSet {
    std::array<TexEntry, kWaysPerSet> ways{};
    uint8_t clock = 0;
  };

  std::array<CacheSet, kNumSets> sets{};
  SDL_BlendMode drawBlend = SDL_BLENDMODE_INVALID;
  bool hasDrawColor = false;
  SDL_Color drawColor{};

  static size_t HashTexSet(const SDL_Texture* tex) noexcept {
    const auto ptr = reinterpret_cast<std::uintptr_t>(tex);
    return static_cast<size_t>(((ptr >> 4U) ^ (ptr >> 12U)) & (kNumSets - 1));
  }

  void ApplyTextureState(SDL_Renderer* /*renderer*/, SDL_Texture* tex, const SDL_Color& col,
                         const SDL_BlendMode blend) {
    auto& set = sets[HashTexSet(tex)];
    TexEntry* emptySlot = nullptr;
    for (auto& way : set.ways) {
      if (way.tex == tex) {
        UpdateHitSlot(way, tex, col, blend);
        return;
      }
      if (emptySlot == nullptr && way.tex == nullptr) {
        emptySlot = &way;
      }
    }
    TexEntry& target = (emptySlot != nullptr) ? *emptySlot : set.ways[(set.clock++) & (kWaysPerSet - 1)];
    target.tex = tex;
    SDL_SetTextureColorMod(tex, col.r, col.g, col.b);
    SDL_SetTextureAlphaMod(tex, col.a);
    SDL_SetTextureBlendMode(tex, blend);
    target.r = col.r;
    target.g = col.g;
    target.b = col.b;
    target.a = col.a;
    target.blend = blend;
  }

  static void UpdateHitSlot(TexEntry& slot, SDL_Texture* tex, const SDL_Color& col, const SDL_BlendMode blend) {
    if (slot.r != col.r || slot.g != col.g || slot.b != col.b) {
      SDL_SetTextureColorMod(tex, col.r, col.g, col.b);
      slot.r = col.r;
      slot.g = col.g;
      slot.b = col.b;
    }
    if (slot.a != col.a) {
      SDL_SetTextureAlphaMod(tex, col.a);
      slot.a = col.a;
    }
    if (slot.blend != blend) {
      SDL_SetTextureBlendMode(tex, blend);
      slot.blend = blend;
    }
  }

  void ApplyDrawBlend(SDL_Renderer* renderer, const SDL_BlendMode blend) {
    if (drawBlend != blend) {
      SDL_SetRenderDrawBlendMode(renderer, blend);
      drawBlend = blend;
    }
  }

  void ApplyDrawColor(SDL_Renderer* renderer, const SDL_Color& col) {
    if (!hasDrawColor || drawColor.r != col.r || drawColor.g != col.g || drawColor.b != col.b || drawColor.a != col.a) {
      SDL_SetRenderDrawColor(renderer, col.r, col.g, col.b, col.a);
      drawColor = col;
      hasDrawColor = true;
    }
  }

  void InvalidateDrawColor() noexcept { hasDrawColor = false; }
};

inline SDL_FColor ToSdlFColor(const SDL_Color& c) {
  return {
      static_cast<float>(c.r) / 255.0f,
      static_cast<float>(c.g) / 255.0f,
      static_cast<float>(c.b) / 255.0f,
      static_cast<float>(c.a) / 255.0f,
  };
}

inline std::array<SDL_FColor, 4> UniformCornerColors(const SDL_Color& c) {
  const SDL_FColor fc = ToSdlFColor(c);
  return {fc, fc, fc, fc};
}

inline std::array<SDL_FColor, 4> ToCornerFColors(const QuadGradient& g) {
  return {ToSdlFColor(g.topLeft), ToSdlFColor(g.topRight), ToSdlFColor(g.bottomRight), ToSdlFColor(g.bottomLeft)};
}

void DrawSprite(SDL_Renderer* renderer, DrawStateCache& state, const SpriteCommand& cmd
#ifdef OCTARINE_PROFILING
                ,
                RenderFrameStats* frameStats, const float scaleX, const float scaleY
#endif
) {
  const SDL_FRect destRect = {cmd.destX, cmd.destY, cmd.destW, cmd.destH};
  const SDL_FRect* srcRectPtr = (cmd.srcRect.w > 0.0f && cmd.srcRect.h > 0.0f) ? &cmd.srcRect : nullptr;
  state.ApplyTextureState(renderer, cmd.texture, cmd.colorMod, cmd.blendMode);
#ifdef OCTARINE_PROFILING
  if (frameStats != nullptr) {
    ++frameStats->sdlDrawTexture;
    frameStats->coveredPixels +=
        static_cast<double>(std::abs(cmd.destW * scaleX)) * static_cast<double>(std::abs(cmd.destH * scaleY));
  }
#endif
  if (cmd.rotation == 0.0F && cmd.flip == SDL_FLIP_NONE) {
    SDL_RenderTexture(renderer, cmd.texture, srcRectPtr, &destRect);
    return;
  }
  const float deg = cmd.rotation * octarine::kRadiansToDegrees;
  SDL_RenderTextureRotated(renderer, cmd.texture, srcRectPtr, &destRect, deg, &cmd.pivot, cmd.flip);
}

void DrawText(SDL_Renderer* renderer, DrawStateCache& state, const TextCommand& cmd
#ifdef OCTARINE_PROFILING
              ,
              RenderFrameStats* frameStats, const float scaleX, const float scaleY
#endif
) {
  if (cmd.texture == nullptr) return;
  state.ApplyTextureState(renderer, cmd.texture, cmd.colorMod, SDL_BLENDMODE_BLEND);
  SDL_RenderTexture(renderer, cmd.texture, nullptr, &cmd.destRect);
#ifdef OCTARINE_PROFILING
  if (frameStats != nullptr) {
    ++frameStats->sdlDrawTexture;
    frameStats->coveredPixels +=
        static_cast<double>(std::abs(cmd.destRect.w * scaleX)) * static_cast<double>(std::abs(cmd.destRect.h * scaleY));
  }
#endif
}

void DrawTileChunk(SDL_Renderer* renderer, DrawStateCache& state, const TileChunkCommand& cmd
#ifdef OCTARINE_PROFILING
                   ,
                   RenderFrameStats* frameStats, const float scaleX, const float scaleY
#endif
) {
  if (cmd.vertices == nullptr || cmd.vertexCount <= 0) {
    return;
  }
  if (cmd.texture != nullptr) {
    state.ApplyTextureState(renderer, cmd.texture, SDL_Color{255, 255, 255, 255}, cmd.blendMode);
  } else {
    state.ApplyDrawBlend(renderer, cmd.blendMode);
  }
  SDL_RenderGeometry(renderer, cmd.texture, cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount);
#ifdef OCTARINE_PROFILING
  if (frameStats != nullptr) {
    ++frameStats->sdlDrawGeometry;
    frameStats->coveredPixels +=
        ComputeIndexedTriangleArea(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount, scaleX, scaleY);
  }
#endif
}

void BuildCapsuleContour(const glm::vec2 p1, const glm::vec2 p2, const glm::vec2 dir, const int arcSegs,
                         const octarine::Rotation2D stepRot, glm::vec2* outCenters, glm::vec2* outNormals) {
  glm::vec2 unitDir{dir.y, -dir.x};
  for (int i = 0; i <= arcSegs; ++i) {
    outCenters[i] = p2;
    outNormals[i] = unitDir;
    unitDir = octarine::Rotate(unitDir, stepRot);
  }
  unitDir = {-dir.y, dir.x};
  for (int i = 0; i <= arcSegs; ++i) {
    outCenters[arcSegs + 1 + i] = p1;
    outNormals[arcSegs + 1 + i] = unitDir;
    unitDir = octarine::Rotate(unitDir, stepRot);
  }
}

class GeometryBatcher {
 public:
  GeometryBatcher(std::vector<SDL_Vertex>& verts, std::vector<int>& indices, DrawStateCache& state,
                  MaterialRegistry* materials, SDL_Texture* whiteTex = nullptr
#ifdef OCTARINE_PROFILING
                  ,
                  RenderFrameStats* frameStats = nullptr, float scaleX = 1.0F, float scaleY = 1.0F
#endif
                  )
      : verts_(&verts),
        indices_(&indices),
        state_(&state),
        materials_(materials),
        white_tex_(whiteTex)
#ifdef OCTARINE_PROFILING
        ,
        frame_stats_(frameStats),
        scale_x_(scaleX),
        scale_y_(scaleY)
#endif
  {
    verts_->clear();
    indices_->clear();
  }

  void SetWhiteTexture(SDL_Texture* whiteTex) noexcept { white_tex_ = whiteTex; }
  void InvalidateDrawColor() noexcept { state_->InvalidateDrawColor(); }

  void SetMaterial(SDL_Renderer* renderer, const std::uint8_t materialId) {
    if (materialId != batch_material_) {
      Flush(renderer);
      batch_material_ = materialId;
    }
  }

  void PushSprite(SDL_Renderer* renderer, const SpriteCommand& cmd, const QuadGradient* gradient = nullptr) {
    if (cmd.texture == nullptr) return;
    const bool sameBatch = (kind_ == BatchKind::Sprite && batch_tex_ == cmd.texture && batch_blend_ == cmd.blendMode);
    if (!sameBatch || verts_->size() + 4 > kMaxBatchVerts) {
#ifdef OCTARINE_PROFILING
      if (sameBatch && frame_stats_ != nullptr) {
        ++frame_stats_->maxVertsSplits;
      }
#endif
      Flush(renderer);
      if (!ResolveTextureInvSize(cmd.texture)) {
        BindActiveMaterial(renderer);
        DrawSprite(renderer, *state_, cmd
#ifdef OCTARINE_PROFILING
                   ,
                   frame_stats_, scale_x_, scale_y_
#endif
        );
        return;
      }
      kind_ = BatchKind::Sprite;
      batch_tex_ = cmd.texture;
      batch_blend_ = cmd.blendMode;
    }

    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
    if (cmd.srcRect.w > 0.0f && cmd.srcRect.h > 0.0f) {
      u0 = cmd.srcRect.x * inv_tex_w_;
      v0 = cmd.srcRect.y * inv_tex_h_;
      u1 = (cmd.srcRect.x + cmd.srcRect.w) * inv_tex_w_;
      v1 = (cmd.srcRect.y + cmd.srcRect.h) * inv_tex_h_;
    }
    const auto flipBits = static_cast<unsigned int>(cmd.flip);
    if ((flipBits & static_cast<unsigned int>(SDL_FLIP_HORIZONTAL)) != 0U) std::swap(u0, u1);
    if ((flipBits & static_cast<unsigned int>(SDL_FLIP_VERTICAL)) != 0U) std::swap(v0, v1);

    const std::array<SDL_FColor, 4> cols =
        (gradient != nullptr) ? ToCornerFColors(*gradient) : UniformCornerColors(cmd.colorMod);
    AppendTransformedQuad(cmd.destX, cmd.destY, cmd.destW, cmd.destH, cmd.pivot, cmd.rotation, cols, u0, v0, u1, v1);
#ifdef OCTARINE_PROFILING
    AddRectOverdraw(cmd.destW, cmd.destH);
#endif
  }

  void PushText(SDL_Renderer* renderer, const TextCommand& cmd) {
    if (cmd.texture == nullptr) return;
    const bool sameBatch =
        (kind_ == BatchKind::Sprite && batch_tex_ == cmd.texture && batch_blend_ == SDL_BLENDMODE_BLEND);
    if (!sameBatch || verts_->size() + 4 > kMaxBatchVerts) {
#ifdef OCTARINE_PROFILING
      if (sameBatch && frame_stats_ != nullptr) {
        ++frame_stats_->maxVertsSplits;
      }
#endif
      Flush(renderer);
      if (!ResolveTextureInvSize(cmd.texture)) {
        BindActiveMaterial(renderer);
        DrawText(renderer, *state_, cmd
#ifdef OCTARINE_PROFILING
                 ,
                 frame_stats_, scale_x_, scale_y_
#endif
        );
        return;
      }
      kind_ = BatchKind::Sprite;
      batch_tex_ = cmd.texture;
      batch_blend_ = SDL_BLENDMODE_BLEND;
    }
    const SDL_FColor fcol = ToSdlFColor(cmd.colorMod);
    const float x0 = cmd.destRect.x;
    const float y0 = cmd.destRect.y;
    const float x1 = x0 + cmd.destRect.w;
    const float y1 = y0 + cmd.destRect.h;
    AppendQuad({x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}, fcol, 0.0f, 0.0f, 1.0f, 1.0f);
#ifdef OCTARINE_PROFILING
    AddRectOverdraw(cmd.destRect.w, cmd.destRect.h);
#endif
  }

  void PushSquare(SDL_Renderer* renderer, const SquareCommand& cmd) {
    EnsureUntextured(renderer, cmd.blendMode, 4);
    const std::array<SDL_FColor, 4> cols =
        cmd.hasCornerColors
            ? std::array<SDL_FColor, 4>{ToSdlFColor(cmd.cornerColors[0]), ToSdlFColor(cmd.cornerColors[1]),
                                        ToSdlFColor(cmd.cornerColors[2]), ToSdlFColor(cmd.cornerColors[3])}
            : UniformCornerColors(cmd.color);
    AppendTransformedQuad(cmd.destRect.x, cmd.destRect.y, cmd.destRect.w, cmd.destRect.h, cmd.pivot, cmd.rotation, cols,
                          0.0f, 0.0f, 1.0f, 1.0f);
#ifdef OCTARINE_PROFILING
    AddRectOverdraw(cmd.destRect.w, cmd.destRect.h);
#endif
  }

  void PushLine(SDL_Renderer* renderer, const LineCommand& cmd, const float renderScale) {
    const float effectiveThickness = std::max(cmd.thickness, 1.0F);
    if (batch_material_ == 0 && effectiveThickness * renderScale <= kHairlineScaleThreshold) {
      Flush(renderer);
      BindActiveMaterial(renderer);
      state_->ApplyDrawBlend(renderer, cmd.blendMode);
      state_->ApplyDrawColor(renderer, cmd.color);
      SDL_RenderLine(renderer, cmd.start.x, cmd.start.y, cmd.end.x, cmd.end.y);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawLines;
      }
#endif
      return;
    }
    const glm::vec2 d{cmd.end.x - cmd.start.x, cmd.end.y - cmd.start.y};
    const float len = glm::length(d);
    if (len < 0.0001f) return;

    EnsureUntextured(renderer, cmd.blendMode, 4);
    const glm::vec2 n = glm::vec2{-d.y, d.x} * (effectiveThickness * 0.5f / len);
    const SDL_FColor fcol = ToSdlFColor(cmd.color);
    AppendQuad({cmd.start.x + n.x, cmd.start.y + n.y}, {cmd.start.x - n.x, cmd.start.y - n.y},
               {cmd.end.x - n.x, cmd.end.y - n.y}, {cmd.end.x + n.x, cmd.end.y + n.y}, fcol, 0.0f, 0.0f, 1.0f, 1.0f);
#ifdef OCTARINE_PROFILING
    AddRectOverdraw(len, effectiveThickness);
#endif
  }

  void PushCircle(SDL_Renderer* renderer, const CircleCommand& cmd, const float renderScale) {
    if (cmd.radiusX <= 0.0f || cmd.radiusY <= 0.0f) return;

    constexpr int kMinOutlineSegments = 16;
    constexpr int kMinFilledSegments = 8;
    const int minSegments = cmd.filled ? kMinFilledSegments : kMinOutlineSegments;
    const float maxR = std::max(cmd.radiusX, cmd.radiusY) * std::max(1.0F, renderScale);
    const int segments = std::clamp(static_cast<int>(maxR * 0.75f), minSegments, kMaxCircleSegments);
    const float step = (2.0f * std::numbers::pi_v<float>) / static_cast<float>(segments);
    const auto stepRot = octarine::Rotation2D::FromRadians(step);
    const bool rotateEllipse = (cmd.rotation != 0.0f) && (cmd.radiusX != cmd.radiusY);
    const auto rot = rotateEllipse ? octarine::Rotation2D::FromRadians(cmd.rotation) : octarine::Rotation2D{};

    if (cmd.filled) {
      PushFilledCircle(renderer, cmd, segments, stepRot, rotateEllipse, rot);
    } else {
      PushOutlineCircle(renderer, cmd, segments, stepRot, rotateEllipse, rot, renderScale);
    }
  }

  void PushTriangle(SDL_Renderer* renderer, const TriangleCommand& cmd, const float renderScale) {
    if (cmd.filled) {
      EnsureUntextured(renderer, cmd.blendMode, 3);
      const SDL_FColor fcol = ToSdlFColor(cmd.color);
      const int base = static_cast<int>(verts_->size());
      const size_t startIdx = verts_->size();
      verts_->push_back({cmd.p1, fcol, {0.0f, 0.0f}});
      verts_->push_back({cmd.p2, fcol, {0.0f, 0.0f}});
      verts_->push_back({cmd.p3, fcol, {0.0f, 0.0f}});
      if (batch_material_ != 0) NormalizeBatchUvs(startIdx);
      indices_->push_back(base);
      indices_->push_back(base + 1);
      indices_->push_back(base + 2);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        const double cross = static_cast<double>(cmd.p2.x - cmd.p1.x) * static_cast<double>(cmd.p3.y - cmd.p1.y) -
                             static_cast<double>(cmd.p2.y - cmd.p1.y) * static_cast<double>(cmd.p3.x - cmd.p1.x);
        frame_stats_->coveredPixels +=
            0.5 * std::abs(cross) * static_cast<double>(std::abs(scale_x_)) * static_cast<double>(std::abs(scale_y_));
      }
#endif
      return;
    }

    const float effectiveThickness = std::max(cmd.thickness, 1.0F);
    const glm::vec2 v[3] = {{cmd.p1.x, cmd.p1.y}, {cmd.p2.x, cmd.p2.y}, {cmd.p3.x, cmd.p3.y}};
    const float twiceArea = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[1].y - v[0].y) * (v[2].x - v[0].x);
    if ((batch_material_ == 0 && effectiveThickness * renderScale <= kHairlineScaleThreshold) ||
        std::abs(twiceArea) < 0.0001f) {
      Flush(renderer);
      BindActiveMaterial(renderer);
      state_->ApplyDrawBlend(renderer, cmd.blendMode);
      state_->ApplyDrawColor(renderer, cmd.color);
      const SDL_FPoint points[4] = {cmd.p1, cmd.p2, cmd.p3, cmd.p1};
      SDL_RenderLines(renderer, points, 4);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawLines;
      }
#endif
      return;
    }

    const float sign = (twiceArea >= 0.0f) ? 1.0f : -1.0f;
    glm::vec2 normals[3];
    for (int i = 0; i < 3; ++i) {
      const glm::vec2 edge = v[(i + 1) % 3] - v[i];
      const float len = glm::length(edge);
      normals[i] = (len > 0.0001f) ? (sign * glm::vec2{edge.y, -edge.x} / len) : glm::vec2{0.0f, 0.0f};
    }
    SDL_FPoint outerPts[3];
    SDL_FPoint innerPts[3];
    for (int i = 0; i < 3; ++i) {
      const glm::vec2 b = normals[(i + 2) % 3] + normals[i];
      const glm::vec2 miter = b * (effectiveThickness / std::max(0.5f, glm::dot(b, b)));
      outerPts[i] = {v[i].x + miter.x, v[i].y + miter.y};
      innerPts[i] = {v[i].x - miter.x, v[i].y - miter.y};
    }
    EnsureUntextured(renderer, cmd.blendMode, 6);
    AppendRingStrip(ToSdlFColor(cmd.color), outerPts, innerPts, 3);
  }

  void PushCapsule(SDL_Renderer* renderer, const CapsuleCommand& cmd, const float renderScale) {
    if (cmd.radius <= 0.0f) {
      PushLine(renderer, LineCommand{cmd.start, cmd.end, cmd.thickness, cmd.color, cmd.blendMode}, renderScale);
      return;
    }
    const glm::vec2 p1{cmd.start.x, cmd.start.y};
    const glm::vec2 p2{cmd.end.x, cmd.end.y};
    const glm::vec2 d = p2 - p1;
    const float len = glm::length(d);
    if (len < 0.0001f) {
      PushCircle(
          renderer,
          CircleCommand{cmd.start, cmd.radius, cmd.radius, 0.0f, cmd.thickness, cmd.color, cmd.blendMode, cmd.filled},
          renderScale);
      return;
    }

    const auto stepRot =
        octarine::Rotation2D::FromRadians(std::numbers::pi_v<float> / static_cast<float>(kCapsuleArcSegs));
    glm::vec2 centers[kMaxCapsuleVerts];
    glm::vec2 normals[kMaxCapsuleVerts];
    BuildCapsuleContour(p1, p2, d / len, kCapsuleArcSegs, stepRot, centers, normals);

    if (!cmd.filled) {
      PushOutlineCapsule(renderer, cmd, centers, normals, kMaxCapsuleVerts, renderScale);
      return;
    }

    SDL_FPoint ringPts[kMaxCapsuleVerts];
    size_t idx = 0;
    for (auto& rp : ringPts) {
      const glm::vec2 pt = centers[idx] + cmd.radius * normals[idx];
      rp = {pt.x, pt.y};
      ++idx;
    }
    const glm::vec2 midpoint = (p1 + p2) * 0.5f;
    EnsureUntextured(renderer, cmd.blendMode, static_cast<size_t>(kMaxCapsuleVerts) + 1u);
    AppendFan(ToSdlFColor(cmd.color), {midpoint.x, midpoint.y}, ringPts, kMaxCapsuleVerts);
#ifdef OCTARINE_PROFILING
    if (frame_stats_ != nullptr) {
      const auto r = static_cast<double>(cmd.radius);
      const double area = (2.0 * r * static_cast<double>(len)) + (std::numbers::pi_v<double> * r * r);
      frame_stats_->coveredPixels +=
          area * static_cast<double>(std::abs(scale_x_)) * static_cast<double>(std::abs(scale_y_));
    }
#endif
  }

  void PushTileChunk(SDL_Renderer* renderer, const TileChunkCommand& cmd) {
    if (cmd.vertices == nullptr || cmd.vertexCount <= 0 || cmd.indices == nullptr || cmd.indexCount <= 0) {
      return;
    }
    const auto vCount = static_cast<size_t>(cmd.vertexCount);
    if (vCount > kMaxBatchVerts) {
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->maxVertsSplits;
      }
#endif
      Flush(renderer);
      BindActiveMaterial(renderer);
      DrawTileChunk(renderer, *state_, cmd
#ifdef OCTARINE_PROFILING
                    ,
                    frame_stats_, scale_x_, scale_y_
#endif
      );
      return;
    }
    if (cmd.texture == nullptr) {
      EnsureUntextured(renderer, cmd.blendMode, vCount);
      AppendIndexedGeometry(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        frame_stats_->coveredPixels +=
            ComputeIndexedTriangleArea(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount, scale_x_, scale_y_);
      }
#endif
      return;
    }
    const bool sameBatch = (kind_ == BatchKind::Sprite && batch_tex_ == cmd.texture && batch_blend_ == cmd.blendMode);
    if (!sameBatch || verts_->size() + vCount > kMaxBatchVerts) {
#ifdef OCTARINE_PROFILING
      if (sameBatch && frame_stats_ != nullptr) {
        ++frame_stats_->maxVertsSplits;
      }
#endif
      Flush(renderer);
      if (!ResolveTextureInvSize(cmd.texture)) {
        BindActiveMaterial(renderer);
        DrawTileChunk(renderer, *state_, cmd
#ifdef OCTARINE_PROFILING
                      ,
                      frame_stats_, scale_x_, scale_y_
#endif
        );
        return;
      }
      kind_ = BatchKind::Sprite;
      batch_tex_ = cmd.texture;
      batch_blend_ = cmd.blendMode;
    }
    AppendIndexedGeometry(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount);
#ifdef OCTARINE_PROFILING
    if (frame_stats_ != nullptr) {
      frame_stats_->coveredPixels +=
          ComputeIndexedTriangleArea(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount, scale_x_, scale_y_);
    }
#endif
  }

  void DrawParticleBatch(SDL_Renderer* renderer, const ParticleBatchCommand& cmd) {
    if (cmd.vertices == nullptr || cmd.indices == nullptr || cmd.vertexCount <= 0 || cmd.indexCount <= 0) {
      return;
    }
    constexpr int kMaxChunkVerts = kMaxParticleBatchVerts;
    static_assert(kMaxChunkVerts % 4 == 0);
    if (cmd.vertexCount > kMaxChunkVerts) {
      const bool isQuadAligned = (cmd.vertexCount % 4 == 0) && (static_cast<std::int64_t>(cmd.indexCount) ==
                                                                (static_cast<std::int64_t>(cmd.vertexCount / 4) * 6));
      if (!isQuadAligned) {
        if (!warned_malformed_particle_batch_) {
          warned_malformed_particle_batch_ = true;
          Logger::Warn("DrawParticleBatch: vertexCount (" + std::to_string(cmd.vertexCount) +
                       ") exceeds kMaxParticleBatchVerts (" + std::to_string(kMaxChunkVerts) +
                       ") without quad-aligned layout (indexCount=" + std::to_string(cmd.indexCount) +
                       "); skipping draw.");
        }
        return;
      }
    }

    Flush(renderer);
    BindActiveMaterial(renderer);

    SDL_Texture* activeTex = cmd.texture;
    if (activeTex == nullptr && batch_material_ != 0 && white_tex_ != nullptr) {
      activeTex = white_tex_;
    }
    if (activeTex != nullptr) {
      state_->ApplyTextureState(renderer, activeTex, SDL_Color{255, 255, 255, 255}, cmd.blendMode);
    } else {
      state_->ApplyDrawBlend(renderer, cmd.blendMode);
    }

    if (cmd.vertexCount <= kMaxChunkVerts) {
      SDL_RenderGeometry(renderer, activeTex, cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawGeometry;
        frame_stats_->coveredPixels +=
            ComputeIndexedTriangleArea(cmd.vertices, cmd.vertexCount, cmd.indices, cmd.indexCount, scale_x_, scale_y_);
      }
#endif
      return;
    }

#ifdef OCTARINE_PROFILING
    if (frame_stats_ != nullptr) {
      frame_stats_->maxVertsSplits += static_cast<std::uint64_t>((cmd.vertexCount - 1) / kMaxChunkVerts);
    }
#endif
    for (int vertOffset = 0; vertOffset < cmd.vertexCount; vertOffset += kMaxChunkVerts) {
      const int sliceVertCount = std::min(kMaxChunkVerts, cmd.vertexCount - vertOffset);
      const int sliceIndexCount = (sliceVertCount / 4) * 6;
      SDL_RenderGeometry(renderer, activeTex, cmd.vertices + vertOffset, sliceVertCount, cmd.indices, sliceIndexCount);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawGeometry;
        frame_stats_->coveredPixels += ComputeIndexedTriangleArea(cmd.vertices + vertOffset, sliceVertCount,
                                                                  cmd.indices, sliceIndexCount, scale_x_, scale_y_);
      }
#endif
    }
  }

  void Flush(SDL_Renderer* renderer) {
    if (verts_->empty()) return;
    BindActiveMaterial(renderer);
    if (kind_ == BatchKind::Sprite) {
      state_->ApplyTextureState(renderer, batch_tex_, SDL_Color{255, 255, 255, 255}, batch_blend_);
      SDL_RenderGeometry(renderer, batch_tex_, verts_->data(), static_cast<int>(verts_->size()), indices_->data(),
                         static_cast<int>(indices_->size()));
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawGeometry;
      }
#endif
    } else if (kind_ == BatchKind::Untextured) {
      // SDL 3.4's GPU 2D renderer uses its color-only vertex shader and bypasses SDL_GPURenderState
      // on untextured draws, so bind a persistent 1x1 white texture whenever a custom material is active.
      if (batch_material_ != 0 && white_tex_ != nullptr) {
        state_->ApplyTextureState(renderer, white_tex_, SDL_Color{255, 255, 255, 255}, batch_blend_);
        SDL_RenderGeometry(renderer, white_tex_, verts_->data(), static_cast<int>(verts_->size()), indices_->data(),
                           static_cast<int>(indices_->size()));
      } else {
        state_->ApplyDrawBlend(renderer, batch_blend_);
        SDL_RenderGeometry(renderer, nullptr, verts_->data(), static_cast<int>(verts_->size()), indices_->data(),
                           static_cast<int>(indices_->size()));
      }
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawGeometry;
      }
#endif
    }
    verts_->clear();
    indices_->clear();
    kind_ = BatchKind::None;
  }

 private:
  static constexpr size_t kMaxBatchVerts = static_cast<size_t>(kMaxParticleBatchVerts);
  bool warned_malformed_particle_batch_{false};
  static constexpr int kMaxCircleSegments = 64;
  static constexpr int kCapsuleArcSegs = 16;
  static constexpr int kMaxCapsuleVerts = (kCapsuleArcSegs + 1) * 2;
  enum class BatchKind : uint8_t { None, Sprite, Untextured };

  void AppendIndexedGeometry(const SDL_Vertex* vertices, const int vertexCount, const int* indices,
                             const int indexCount) {
    const int base = static_cast<int>(verts_->size());
    verts_->insert(verts_->end(), vertices, vertices + vertexCount);
    indices_->reserve(indices_->size() + static_cast<size_t>(indexCount));
    for (int i = 0; i < indexCount; ++i) {
      indices_->push_back(base + indices[i]);
    }
  }

  void AppendTransformedQuad(const float destX, const float destY, const float destW, const float destH,
                             const SDL_FPoint& pivot, const float rotation, const std::array<SDL_FColor, 4>& cols,
                             const float u0, const float v0, const float u1, const float v1) {
    if (rotation == 0.0F) {
      const float x1 = destX + destW;
      const float y1 = destY + destH;
      AppendQuad({destX, destY}, {x1, destY}, {x1, y1}, {destX, y1}, cols[0], cols[1], cols[2], cols[3], u0, v0, u1,
                 v1);
      return;
    }

    const glm::vec2 centre = {destX + pivot.x, destY + pivot.y};
    const auto rot = octarine::Rotation2D::FromRadians(rotation);
    const float lx0 = -pivot.x;
    const float ly0 = -pivot.y;
    const float lx1 = destW - pivot.x;
    const float ly1 = destH - pivot.y;
    const glm::vec2 p0 = centre + octarine::Rotate(glm::vec2{lx0, ly0}, rot);
    const glm::vec2 p1 = centre + octarine::Rotate(glm::vec2{lx1, ly0}, rot);
    const glm::vec2 p2 = centre + octarine::Rotate(glm::vec2{lx1, ly1}, rot);
    const glm::vec2 p3 = centre + octarine::Rotate(glm::vec2{lx0, ly1}, rot);
    AppendQuad({p0.x, p0.y}, {p1.x, p1.y}, {p2.x, p2.y}, {p3.x, p3.y}, cols[0], cols[1], cols[2], cols[3], u0, v0, u1,
               v1);
  }

  void EnsureUntextured(SDL_Renderer* renderer, const SDL_BlendMode blend, const size_t neededVerts) {
    const bool sameBatch = (kind_ == BatchKind::Untextured && batch_blend_ == blend);
    if (!sameBatch || verts_->size() + neededVerts > kMaxBatchVerts) {
#ifdef OCTARINE_PROFILING
      if (sameBatch && frame_stats_ != nullptr) {
        ++frame_stats_->maxVertsSplits;
      }
#endif
      Flush(renderer);
      kind_ = BatchKind::Untextured;
      batch_blend_ = blend;
    }
  }

  void PushFilledCircle(SDL_Renderer* renderer, const CircleCommand& cmd, const int segments,
                        const octarine::Rotation2D stepRot, const bool rotateEllipse, const octarine::Rotation2D rot) {
    SDL_FPoint ringPts[kMaxCircleSegments];
    glm::vec2 unitDir{1.0f, 0.0f};
    for (int i = 0; i < segments; ++i) {
      glm::vec2 offset{cmd.radiusX * unitDir.x, cmd.radiusY * unitDir.y};
      if (rotateEllipse) offset = octarine::Rotate(offset, rot);
      ringPts[i] = {cmd.center.x + offset.x, cmd.center.y + offset.y};
      unitDir = octarine::Rotate(unitDir, stepRot);
    }
    EnsureUntextured(renderer, cmd.blendMode, static_cast<size_t>(segments) + 1u);
    AppendFan(ToSdlFColor(cmd.color), cmd.center, ringPts, segments);
#ifdef OCTARINE_PROFILING
    if (frame_stats_ != nullptr) {
      frame_stats_->coveredPixels += std::numbers::pi_v<double> *
                                     static_cast<double>(std::abs(cmd.radiusX * scale_x_)) *
                                     static_cast<double>(std::abs(cmd.radiusY * scale_y_));
    }
#endif
  }

  void PushOutlineCircle(SDL_Renderer* renderer, const CircleCommand& cmd, const int segments,
                         const octarine::Rotation2D stepRot, const bool rotateEllipse, const octarine::Rotation2D rot,
                         const float renderScale) {
    const float effectiveThickness = std::max(cmd.thickness, 1.0F);
    if (batch_material_ == 0 && effectiveThickness * renderScale <= kHairlineScaleThreshold) {
      Flush(renderer);
      BindActiveMaterial(renderer);
      state_->ApplyDrawBlend(renderer, cmd.blendMode);
      state_->ApplyDrawColor(renderer, cmd.color);
      SDL_FPoint points[kMaxCircleSegments + 1];
      glm::vec2 unitDir{1.0f, 0.0f};
      for (int i = 0; i < segments; ++i) {
        glm::vec2 offset{cmd.radiusX * unitDir.x, cmd.radiusY * unitDir.y};
        if (rotateEllipse) offset = octarine::Rotate(offset, rot);
        points[i] = {cmd.center.x + offset.x, cmd.center.y + offset.y};
        unitDir = octarine::Rotate(unitDir, stepRot);
      }
      points[segments] = points[0];
      SDL_RenderLines(renderer, points, segments + 1);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawLines;
      }
#endif
      return;
    }

    const float halfT = effectiveThickness * 0.5f;
    const float outRx = cmd.radiusX + halfT;
    const float outRy = cmd.radiusY + halfT;
    const float inRx = std::max(0.0f, cmd.radiusX - halfT);
    const float inRy = std::max(0.0f, cmd.radiusY - halfT);
    SDL_FPoint outerPts[kMaxCircleSegments];
    SDL_FPoint innerPts[kMaxCircleSegments];
    glm::vec2 unitDir{1.0f, 0.0f};
    for (int i = 0; i < segments; ++i) {
      glm::vec2 outOff{outRx * unitDir.x, outRy * unitDir.y};
      glm::vec2 inOff{inRx * unitDir.x, inRy * unitDir.y};
      if (rotateEllipse) {
        outOff = octarine::Rotate(outOff, rot);
        inOff = octarine::Rotate(inOff, rot);
      }
      outerPts[i] = {cmd.center.x + outOff.x, cmd.center.y + outOff.y};
      innerPts[i] = {cmd.center.x + inOff.x, cmd.center.y + inOff.y};
      unitDir = octarine::Rotate(unitDir, stepRot);
    }
    EnsureUntextured(renderer, cmd.blendMode, static_cast<size_t>(segments) * 2u);
    AppendRingStrip(ToSdlFColor(cmd.color), outerPts, innerPts, segments);
  }

  void PushOutlineCapsule(SDL_Renderer* renderer, const CapsuleCommand& cmd, const glm::vec2* centers,
                          const glm::vec2* normals, const int totalVerts, const float renderScale) {
    const float effectiveThickness = std::max(cmd.thickness, 1.0F);
    if (batch_material_ == 0 && effectiveThickness * renderScale <= kHairlineScaleThreshold) {
      Flush(renderer);
      BindActiveMaterial(renderer);
      state_->ApplyDrawBlend(renderer, cmd.blendMode);
      state_->ApplyDrawColor(renderer, cmd.color);
      SDL_FPoint points[kMaxCapsuleVerts + 1];
      for (int i = 0; i < totalVerts; ++i) {
        points[i] = {centers[i].x + cmd.radius * normals[i].x, centers[i].y + cmd.radius * normals[i].y};
      }
      points[totalVerts] = points[0];
      SDL_RenderLines(renderer, points, totalVerts + 1);
#ifdef OCTARINE_PROFILING
      if (frame_stats_ != nullptr) {
        ++frame_stats_->sdlDrawLines;
      }
#endif
      return;
    }

    const float halfT = effectiveThickness * 0.5f;
    const float outR = cmd.radius + halfT;
    const float inR = std::max(0.0f, cmd.radius - halfT);
    SDL_FPoint outerPts[kMaxCapsuleVerts];
    SDL_FPoint innerPts[kMaxCapsuleVerts];
    for (int i = 0; i < totalVerts; ++i) {
      outerPts[i] = {centers[i].x + outR * normals[i].x, centers[i].y + outR * normals[i].y};
      innerPts[i] = {centers[i].x + inR * normals[i].x, centers[i].y + inR * normals[i].y};
    }
    EnsureUntextured(renderer, cmd.blendMode, static_cast<size_t>(totalVerts) * 2u);
    AppendRingStrip(ToSdlFColor(cmd.color), outerPts, innerPts, totalVerts);
  }

  bool ResolveTextureInvSize(SDL_Texture* tex) {
    if (tex == cached_size_tex_) {
      inv_tex_w_ = cached_inv_w_;
      inv_tex_h_ = cached_inv_h_;
      return cached_inv_w_ > 0.0f && cached_inv_h_ > 0.0f;
    }
    float w = 0.0f;
    float h = 0.0f;
    if (!SDL_GetTextureSize(tex, &w, &h) || w <= 0.0f || h <= 0.0f) {
      return false;
    }
    cached_size_tex_ = tex;
    cached_inv_w_ = 1.0f / w;
    cached_inv_h_ = 1.0f / h;
    inv_tex_w_ = cached_inv_w_;
    inv_tex_h_ = cached_inv_h_;
    return true;
  }

  void AppendQuad(const SDL_FPoint p0, const SDL_FPoint p1, const SDL_FPoint p2, const SDL_FPoint p3,
                  const SDL_FColor& c0, const SDL_FColor& c1, const SDL_FColor& c2, const SDL_FColor& c3,
                  const float u0, const float v0, const float u1, const float v1) {
    const int base = static_cast<int>(verts_->size());
    verts_->push_back({p0, c0, {u0, v0}});
    verts_->push_back({p1, c1, {u1, v0}});
    verts_->push_back({p2, c2, {u1, v1}});
    verts_->push_back({p3, c3, {u0, v1}});
    indices_->push_back(base);
    indices_->push_back(base + 1);
    indices_->push_back(base + 2);
    indices_->push_back(base);
    indices_->push_back(base + 2);
    indices_->push_back(base + 3);
  }

  void AppendQuad(const SDL_FPoint p0, const SDL_FPoint p1, const SDL_FPoint p2, const SDL_FPoint p3,
                  const SDL_FColor& col, const float u0, const float v0, const float u1, const float v1) {
    AppendQuad(p0, p1, p2, p3, col, col, col, col, u0, v0, u1, v1);
  }

  void AppendFan(const SDL_FColor& col, const SDL_FPoint center, const SDL_FPoint* ringPts, const int count) {
    const size_t startIdx = verts_->size();
    const int base = static_cast<int>(startIdx);
    verts_->push_back({center, col, {0.0f, 0.0f}});
    for (int i = 0; i < count; ++i) {
      verts_->push_back({ringPts[i], col, {0.0f, 0.0f}});
    }
    if (batch_material_ != 0) NormalizeBatchUvs(startIdx);
    for (int i = 0; i < count; ++i) {
      indices_->push_back(base);
      indices_->push_back(base + i + 1);
      indices_->push_back(base + ((i + 1 == count) ? 1 : (i + 2)));
    }
  }

  void AppendRingStrip(const SDL_FColor& col, const SDL_FPoint* outerPts, const SDL_FPoint* innerPts, const int count) {
    const size_t startIdx = verts_->size();
    const int base = static_cast<int>(startIdx);
    for (int i = 0; i < count; ++i) {
      verts_->push_back({outerPts[i], col, {0.0f, 0.0f}});
      verts_->push_back({innerPts[i], col, {0.0f, 0.0f}});
      const int next = (i + 1 == count) ? 0 : (i + 1);
      indices_->push_back(base + 2 * i);
      indices_->push_back(base + 2 * i + 1);
      indices_->push_back(base + 2 * next);
      indices_->push_back(base + 2 * next);
      indices_->push_back(base + 2 * i + 1);
      indices_->push_back(base + 2 * next + 1);
    }
    if (batch_material_ != 0) NormalizeBatchUvs(startIdx);
  }

  void NormalizeBatchUvs(const size_t startIdx) noexcept {
    auto& verts = *verts_;
    if (startIdx >= verts.size()) return;
    float minX = verts[startIdx].position.x;
    float maxX = minX;
    float minY = verts[startIdx].position.y;
    float maxY = minY;
    for (size_t i = startIdx + 1; i < verts.size(); ++i) {
      minX = std::min(minX, verts[i].position.x);
      maxX = std::max(maxX, verts[i].position.x);
      minY = std::min(minY, verts[i].position.y);
      maxY = std::max(maxY, verts[i].position.y);
    }
    const float invW = (maxX > minX) ? (1.0f / (maxX - minX)) : 0.0f;
    const float invH = (maxY > minY) ? (1.0f / (maxY - minY)) : 0.0f;
    for (size_t i = startIdx; i < verts.size(); ++i) {
      verts[i].tex_coord.x = (verts[i].position.x - minX) * invW;
      verts[i].tex_coord.y = (verts[i].position.y - minY) * invH;
    }
  }

  void BindActiveMaterial(SDL_Renderer* renderer) const {
    if (materials_ != nullptr) {
      materials_->BindMaterial(renderer, batch_material_);
    }
  }

#ifdef OCTARINE_PROFILING
  void AddRectOverdraw(const float w, const float h) noexcept {
    if (frame_stats_ != nullptr) {
      frame_stats_->coveredPixels +=
          static_cast<double>(std::abs(w * scale_x_)) * static_cast<double>(std::abs(h * scale_y_));
    }
  }
#endif

  std::vector<SDL_Vertex>* verts_;
  std::vector<int>* indices_;
  DrawStateCache* state_;
  MaterialRegistry* materials_ = nullptr;
  SDL_Texture* white_tex_ = nullptr;
#ifdef OCTARINE_PROFILING
  RenderFrameStats* frame_stats_ = nullptr;
#endif
  BatchKind kind_ = BatchKind::None;
  std::uint8_t batch_material_ = 0;
  SDL_Texture* batch_tex_ = nullptr;
  SDL_BlendMode batch_blend_ = SDL_BLENDMODE_NONE;
  float inv_tex_w_ = 0.0f;
  float inv_tex_h_ = 0.0f;
  SDL_Texture* cached_size_tex_ = nullptr;
  float cached_inv_w_ = 0.0f;
  float cached_inv_h_ = 0.0f;
#ifdef OCTARINE_PROFILING
  float scale_x_ = 1.0F;
  float scale_y_ = 1.0F;
#endif
};

void DispatchRenderCommand(SDL_Renderer* renderer, const RenderQueue& renderQueue, const RenderKey& key,
                           GeometryBatcher& batcher, const float renderScale) {
  switch (key.type) {
    case RenderableType::SPRITE:
      batcher.PushSprite(renderer, key.payload.sprite, renderQueue.GetGradient(key.gradientId));
      break;
    case RenderableType::SQUARE_PRIMITIVE:
      batcher.PushSquare(renderer, key.payload.square);
      break;
    case RenderableType::TEXT:
      batcher.PushText(renderer, key.payload.text);
      break;
    case RenderableType::CIRCLE_PRIMITIVE:
      batcher.PushCircle(renderer, key.payload.circle, renderScale);
      break;
    case RenderableType::LINE_PRIMITIVE:
      batcher.PushLine(renderer, key.payload.line, renderScale);
      break;
    case RenderableType::TRIANGLE_PRIMITIVE:
      batcher.PushTriangle(renderer, key.payload.triangle, renderScale);
      break;
    case RenderableType::CAPSULE_PRIMITIVE:
      batcher.PushCapsule(renderer, key.payload.capsule, renderScale);
      break;
    case RenderableType::TILE_CHUNK:
      batcher.PushTileChunk(renderer, key.payload.tileChunk);
      break;
    case RenderableType::PARTICLE_BATCH:
      batcher.DrawParticleBatch(renderer, key.payload.particleBatch);
      break;
    default:
      batcher.Flush(renderer);
      Logger::Error("Unknown renderable type");
      break;
  }
}

struct WorldPostSplitTracker {
  bool bloomPending = false;
  bool worldPostPending = false;
  unsigned int bloomMaxLayer = 0U;
  unsigned int worldMaxLayer = 0U;

  void Init(const MaterialRegistry* materials) noexcept {
    if (materials == nullptr || !materials->IsGpuSupported()) {
      return;
    }
#ifndef OCTARINE_SHIPPED
    const auto ablations = Renderer::GetPostProcessAblations();
    worldPostPending = !ablations.disableWorldPost && (materials->GetWorldPostProcessMaterial() != 0U);
    const bool fusedActive = worldPostPending && materials->IsBloomFusedWithWorldPost();
    const bool canCompositeBloom = fusedActive || (materials->GetBloomConfig().compositeMat != 0U);
    bloomPending = !ablations.disableBloom && materials->IsBloomConfigured() && canCompositeBloom;
#else
    worldPostPending = (materials->GetWorldPostProcessMaterial() != 0U);
    const bool fusedActive = worldPostPending && materials->IsBloomFusedWithWorldPost();
    const bool canCompositeBloom = fusedActive || (materials->GetBloomConfig().compositeMat != 0U);
    bloomPending = materials->IsBloomConfigured() && canCompositeBloom;
#endif
    if (bloomPending) {
      bloomMaxLayer =
          fusedActive ? materials->GetWorldPostProcessMaxLayer() : materials->GetBloomConfig().maxWorldLayer;
    }
    worldMaxLayer = worldPostPending ? materials->GetWorldPostProcessMaxLayer() : 0U;
  }

  [[nodiscard]] bool HasPending() const noexcept { return bloomPending || worldPostPending; }

  std::pair<bool, bool> TakeReadyPasses(const unsigned int keyLayer) noexcept {
    const bool doBloom = bloomPending && (keyLayer > bloomMaxLayer);
    const bool doWorld = worldPostPending && (keyLayer > worldMaxLayer);
    if (doBloom) bloomPending = false;
    if (doWorld) worldPostPending = false;
    return {doBloom, doWorld};
  }
};

struct ScopedSuspendClipRect {
  SDL_Renderer* renderer = nullptr;
  const SDL_Rect* savedClip = nullptr;

  ScopedSuspendClipRect(SDL_Renderer* r, const RenderQueue& rq, const std::uint8_t clipId)
      : renderer(r), savedClip(clipId != 0 ? rq.GetClipRect(clipId) : nullptr) {
    if (savedClip != nullptr) SDL_SetRenderClipRect(renderer, nullptr);
  }
  ~ScopedSuspendClipRect() {
    if (savedClip != nullptr) SDL_SetRenderClipRect(renderer, savedClip);
  }
  ScopedSuspendClipRect(const ScopedSuspendClipRect&) = delete;
  ScopedSuspendClipRect& operator=(const ScopedSuspendClipRect&) = delete;
  ScopedSuspendClipRect(ScopedSuspendClipRect&&) = delete;
  ScopedSuspendClipRect& operator=(ScopedSuspendClipRect&&) = delete;
};

}  // namespace

void Renderer::RunPostScenePasses(SDL_Renderer* sdlRenderer) const {
  if (post_scene_passes_.empty()) return;
  for (const auto& pass : post_scene_passes_) {
    const RenderPassContext passCtx{sdlRenderer,   scene_texture_, material_registry_, logical_width_, logical_height_,
                                    target_width_, target_height_, render_scale_x_,    render_scale_y_};
    pass(passCtx);
  }
  if (material_registry_ != nullptr) {
    material_registry_->ResetMaterial(sdlRenderer);
  }
  SDL_SetRenderTarget(sdlRenderer, scene_texture_);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.rtSwitches;
#endif
  SDL_SetRenderScale(sdlRenderer, render_scale_x_, render_scale_y_);
}

void Renderer::DrawQueue(const RenderQueue& renderQueue, SDL_Renderer* renderer) const {
  const float renderScale = std::max(render_scale_x_, render_scale_y_);
  DrawStateCache state{};
#ifdef OCTARINE_PROFILING
  GeometryBatcher batcher(batch_verts_, batch_indices_, state, material_registry_, white_texture_, &frame_stats_,
                          render_scale_x_, render_scale_y_);
#else
  GeometryBatcher batcher(batch_verts_, batch_indices_, state, material_registry_, white_texture_);
#endif
  WorldPostSplitTracker worldSplit;
  worldSplit.Init(material_registry_);
  std::uint8_t activeClipId = 0;

  auto flushAndSplitWorldPasses = [&](const bool doBloom, const bool doWorldPost) {
    batcher.Flush(renderer);
    const ScopedSuspendClipRect suspendClip(renderer, renderQueue, activeClipId);
    RunWorldPostPasses(renderer, doBloom, doWorldPost);
    batcher.InvalidateDrawColor();
  };

  for (const RenderKey& key : renderQueue) {
    const auto keyLayer = static_cast<unsigned int>(key.sortKey >> 48U);
    if (const auto [doBloom, doWorld] = worldSplit.TakeReadyPasses(keyLayer); doBloom || doWorld) {
      flushAndSplitWorldPasses(doBloom, doWorld);
    }
    if (key.clipId != activeClipId) {
      batcher.Flush(renderer);
      activeClipId = key.clipId;
      SDL_SetRenderClipRect(renderer, renderQueue.GetClipRect(activeClipId));
    }
    if (key.materialId != 0 && white_texture_ == nullptr && material_registry_ != nullptr) {
      batcher.SetWhiteTexture(EnsureWhiteTexture(renderer));
    }
    batcher.SetMaterial(renderer, key.materialId);
    DispatchRenderCommand(renderer, renderQueue, key, batcher, renderScale);
  }
  if (worldSplit.HasPending()) {
    flushAndSplitWorldPasses(worldSplit.bloomPending, worldSplit.worldPostPending);
  } else {
    batcher.Flush(renderer);
  }
  if (material_registry_ != nullptr) {
    material_registry_->ResetMaterial(renderer);
  }
  if (activeClipId != 0) {
    SDL_SetRenderClipRect(renderer, nullptr);
  }
  RunPostScenePasses(renderer);
}
