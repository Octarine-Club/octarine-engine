#pragma once

#include <SDL3/SDL.h>

#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Game/EngineOptions.h"
#include "Renderer/RenderQueue.h"

class MaterialRegistry;
class Registry;

#if !defined(OCTARINE_SHIPPED) || defined(OCTARINE_PROFILING)
// Per-frame live renderer and GPU counter snapshot (populated only when OCTARINE_PROFILING is defined).
struct RenderFrameStats {
  std::uint64_t sdlDrawGeometry = 0;
  std::uint64_t sdlDrawTexture = 0;
  std::uint64_t sdlDrawLines = 0;
  std::uint64_t maxVertsSplits = 0;
  std::uint64_t rtSwitches = 0;
  std::uint64_t rtClears = 0;
  std::uint64_t fullscreenPasses = 0;
  std::uint64_t gpuStateBinds = 0;
  std::uint64_t gpuStateRebuilds = 0;
  std::uint64_t uboUploads = 0;
  std::uint64_t uboUploadBytes = 0;
  std::uint64_t textTexCreates = 0;
  std::uint64_t textTexBytes = 0;
  std::uint64_t estimatedOverdrawX100 = 0;
  double coveredPixels = 0.0;

  void Reset() noexcept { *this = RenderFrameStats{}; }

  [[nodiscard]] static std::uint64_t ComputeEstimatedOverdrawX100(const double coveredPixelArea, const int targetWidth,
                                                                  const int targetHeight) noexcept {
    if (coveredPixelArea <= 0.0 || targetWidth <= 0 || targetHeight <= 0) {
      return 0U;
    }
    const double screenArea = static_cast<double>(targetWidth) * static_cast<double>(targetHeight);
    const double ratioX100 = (coveredPixelArea / screenArea) * 100.0;
    if (!std::isfinite(ratioX100) || ratioX100 <= 0.0) {
      return 0U;
    }
    return static_cast<std::uint64_t>(std::llround(ratioX100));
  }
};
#endif

// Owns the off-screen scene target the game renders into each frame, plus SDL_RenderTarget
// switching and presentation. Game::Render orchestrates the frame sequence (BeginScene, DrawQueue,
// EndScene, CompositeSceneToWindow, Present).
//
// The scene texture is sized to the window at creation time. Lifetime tracks the SDL renderer:
// CreateScene is called after the renderer is initialized, and DestroyScene before destruction.
// Window resizing preserves the original render target size and relies on SDL letterboxing.
class Renderer {
 public:
  struct RenderPassContext {
    SDL_Renderer* sdlRenderer = nullptr;
    SDL_Texture* sceneTexture = nullptr;
    MaterialRegistry* materials = nullptr;
    int logicalWidth = 0;
    int logicalHeight = 0;
    int targetWidth = 0;
    int targetHeight = 0;
    float renderScaleX = 1.0F;
    float renderScaleY = 1.0F;
  };

  using RenderPassCallback = std::function<void(const RenderPassContext&)>;

  Renderer();
  ~Renderer();

  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;
  Renderer(Renderer&&) = delete;
  Renderer& operator=(Renderer&&) = delete;

  // Allocate the scene render target. Must run after SDL_CreateRenderer. Returns false (and
  // leaves the renderer in a no-scene state) when SDL_CreateTexture fails - caller logs.
  bool CreateScene(SDL_Renderer* sdlRenderer, int width, int height);

  // Dynamically resize the backing scene render target to `targetPixelW` x `targetPixelH` while
  // preserving the logical coordinate space (`logical_width_` x `logical_height_`).
  bool EnsureSceneTargetSize(SDL_Renderer* sdlRenderer, int targetPixelW, int targetPixelH);

  // Updates the logical coordinate space and synchronizes the HiDPI render scale against target dimensions.
  void SetLogicalSize(int logicalW, int logicalH);
  [[nodiscard]] int GetLogicalWidth() const { return logical_width_; }
  [[nodiscard]] int GetLogicalHeight() const { return logical_height_; }
  [[nodiscard]] int GetTargetWidth() const noexcept { return target_width_; }
  [[nodiscard]] int GetTargetHeight() const noexcept { return target_height_; }
  [[nodiscard]] int GetBloomWidth() const noexcept { return bloom_width_; }
  [[nodiscard]] int GetBloomHeight() const noexcept { return bloom_height_; }

  // Pull-based estimated byte footprint across allocated render targets (scene, post-scene ping-pong,
  // bloom pair, and software backbuffer when running on the SDL software renderer).
  [[nodiscard]] std::uint64_t GetEstimatedRenderTargetBytes() const noexcept;

  // Computes the logical scene size for the specified window backbuffer size under `mode`.
  // Under `PresentationMode::Expand`, picks an integer pixel scale factor k >= 1 (stepping up to k+1
  // on non-16:9 HiDPI displays like 2256x1504 when one axis reaches (k+1)*base and both axes retain
  // >= 80% of base coverage) so targetPixels = logical * k exact, falling back to expanding
  // `baseW`/`baseH` when the window is smaller than 1x base resolution.
  [[nodiscard]] static std::pair<int, int> ComputeLogicalSceneSize(int baseW, int baseH, int windowW, int windowH,
                                                                   PresentationMode mode, float minAspect = 0.0F,
                                                                   float maxAspect = 0.0F);

  // Computes the scene render-target pixel dimensions for a logical scene (`logicalW` x `logicalH`)
  // composited into `compositeRect` under `mode`. Under `PresentationMode::Expand`, caps the
  // off-screen scene RT at logical bounds so HiDPI/4K displays render nearest-neighbor pixel art
  // at logical resolution and upscale cleanly to `compositeRect` in CompositeSceneToWindow.
  [[nodiscard]] static std::pair<int, int> ComputeSceneTargetSize(int logicalW, int logicalH,
                                                                  const SDL_FRect& compositeRect,
                                                                  PresentationMode mode) noexcept;

  // Destroy the scene texture. Idempotent; safe to call when CreateScene never ran or failed.
  // Must run before SDL_DestroyRenderer.
  void DestroyScene();

  // Phase 1: bind the scene texture as the render target and clear to the engine's scene-bg
  // grey. Subsequent DrawQueue / per-frame draw calls land in the scene texture.
  void BeginScene(SDL_Renderer* sdlRenderer) const;

  // Phase 2: walk a sorted RenderQueue and dispatch each command to SDL_Render*. Texture/font
  // resolution happens in the producer systems (cmd.texture is already a live handle).
  void DrawQueue(const RenderQueue& renderQueue, SDL_Renderer* sdlRenderer) const;

  // Phase 3: unbind the scene texture (RT becomes the window backbuffer) and optionally clear that
  // backbuffer to black (skipped when the subsequent CompositeSceneToWindow covers the full window).
  void EndScene(SDL_Renderer* sdlRenderer, bool clearBackbuffer = true) const;

  // Composite: blit the full scene texture into the window backbuffer.
  void CompositeSceneToWindow(SDL_Renderer* sdlRenderer, const SDL_FRect* destRect = nullptr) const;

#ifndef OCTARINE_SHIPPED
  // Windowless offscreen GPU composite: when a post-process material (e.g. access_composite) is active
  // and not ablated, renders scene_texture_ into post_scene_texture_ with that material without binding
  // a swapchain backbuffer. Returns true when post_scene_texture_ was rendered, false when skipped.
  bool CompositeSceneOffscreen(SDL_Renderer* sdlRenderer) const;

  struct PostProcessAblationFlags {
    bool disableBloom = false;
    bool disableWorldPost = false;
    bool disableAccessPost = false;
  };

  // Pure env parsing helpers for OCTARINE_DISABLE_BLOOM, OCTARINE_DISABLE_WORLD_POST,
  // and OCTARINE_DISABLE_ACCESS_POST (stripped completely in OCTARINE_SHIPPED).
  [[nodiscard]] static bool ParseAblationEnvFlag(std::string_view value) noexcept;
  [[nodiscard]] static PostProcessAblationFlags ParsePostProcessAblations(
      std::string_view disableBloomEnv, std::string_view disableWorldPostEnv,
      std::string_view disableAccessPostEnv) noexcept;
  [[nodiscard]] static PostProcessAblationFlags GetPostProcessAblations() noexcept;
  static void SetPostProcessAblationsOverrideForTest(std::optional<PostProcessAblationFlags> overrideFlags) noexcept;
#endif

#ifdef OCTARINE_PROFILING
  void ResetFrameStats() const noexcept { frame_stats_.Reset(); }
  void FinalizeFrameStats() const noexcept {
    frame_stats_.estimatedOverdrawX100 =
        RenderFrameStats::ComputeEstimatedOverdrawX100(frame_stats_.coveredPixels, target_width_, target_height_);
  }
  [[nodiscard]] const RenderFrameStats& GetFrameStats() const noexcept { return frame_stats_; }
  [[nodiscard]] static bool IsGpuSyncPassesEnabled() noexcept;
  static void SetGpuSyncPassesOverrideForTest(std::optional<bool> overrideEnabled) noexcept;
#endif

  // Computes the destination rectangle inside the window backbuffer (`windowW` x `windowH`)
  // for compositing the logical scene texture (`sceneW` x `sceneH`) under `mode`.
  [[nodiscard]] static SDL_FRect ComputeCompositeRect(int sceneW, int sceneH, int windowW, int windowH,
                                                      PresentationMode mode);

  // Resolves the composited render-target pixel dimensions for `logicalW` x `logicalH` under `mode`,
  // falling back to logical dimensions when `sdlRenderer` is null or output size is unavailable.
  [[nodiscard]] static std::pair<float, float> ComputeCompositeSize(int logicalW, int logicalH,
                                                                    SDL_Renderer* sdlRenderer, PresentationMode mode);

  // Phase 4: flip. SDL_RenderPresent stays inside Renderer so the engine has exactly one
  // present site per frame.
  void Present(SDL_Renderer* sdlRenderer) const;

  // Applies VSync state to the SDL renderer and configures platform-specific swapchain properties
  // (such as CAMetalLayer direct-display compositing on macOS). Must be called on the main thread.
  static void ApplyVSync(SDL_Renderer* sdlRenderer, bool enabled);

  // Convenience forwarding helper to configure per-layer Y-sorting on a RenderQueue.
  static void SetLayerYSort(RenderQueue& renderQueue, const unsigned int layer, const bool enabled,
                            const float bandPx = RenderKey::kDefaultYBandPx) noexcept {
    renderQueue.SetLayerYSort(layer, enabled, bandPx);
  }

  static void set_layer_y_sort(RenderQueue& renderQueue, const unsigned int layer, const bool enabled,
                               const float bandPx = RenderKey::kDefaultYBandPx) noexcept {
    renderQueue.SetLayerYSort(layer, enabled, bandPx);
  }

  // Optional post-scene render passes executed at the end of DrawQueue while scene_texture_ is active.
  void AddPostScenePass(RenderPassCallback pass) {
    if (pass) post_scene_passes_.push_back(std::move(pass));
  }
  void ClearPostScenePasses() noexcept { post_scene_passes_.clear(); }
  [[nodiscard]] size_t PostScenePassCount() const noexcept { return post_scene_passes_.size(); }

  void SetMaterialRegistry(MaterialRegistry* materials) noexcept { material_registry_ = materials; }
  [[nodiscard]] MaterialRegistry* GetMaterialRegistry() const noexcept { return material_registry_; }

  // Executes an in-scene fullscreen material pass over scene_texture_ using post_scene_texture_
  // as a ping-pong scratch render target. Returns false when no scene texture or material is active.
  bool ApplyFullscreenPass(SDL_Renderer* sdlRenderer, std::uint8_t materialId) const;

  // Hand RenderDebugGUI access to the scene texture.
  // Returns nullptr when CreateScene never ran (headless / bake / pre-Init paths).
  [[nodiscard]] SDL_Texture* GetSceneTexture() const { return scene_texture_; }

  [[nodiscard]] float GetRenderScale() const {
    return render_scale_x_ > render_scale_y_ ? render_scale_x_ : render_scale_y_;
  }
  [[nodiscard]] float GetRenderScaleX() const noexcept { return render_scale_x_; }
  [[nodiscard]] float GetRenderScaleY() const noexcept { return render_scale_y_; }

  // Dev/headless capture: read the scene texture back to a surface and write it to `path`
  // (PNG when ending in `.png`, BMP otherwise). Lets a headless run (SDL_VIDEODRIVER=dummy,
  // software renderer) or DevListen capture produce a viewable frame of what was rendered.
  // Returns false (and logs) if there's no scene texture, the readback fails, or the write fails.
  bool CaptureScene(SDL_Renderer* sdlRenderer, const std::string& path) const;

 private:
  bool EnsurePostSceneTexture(SDL_Renderer* sdlRenderer) const;
  bool EnsureBloomTargets(SDL_Renderer* sdlRenderer, float resolutionScale) const;
  void DestroyBloomTargets() const noexcept;
  bool RunBloomPass(SDL_Renderer* sdlRenderer, bool skipComposite) const;
  void BindFusedBloomTexture(SDL_Renderer* sdlRenderer, std::uint8_t worldMat, bool bloomProduced) const;
  void ExecuteWorldPostPass(SDL_Renderer* sdlRenderer, std::uint8_t worldMat, bool fuseBloom, bool bloomProduced) const;
  void RunWorldPostPasses(SDL_Renderer* sdlRenderer, bool runBloom, bool runWorldPost) const;
  void RunPostScenePasses(SDL_Renderer* sdlRenderer) const;
  SDL_Texture* EnsureWhiteTexture(SDL_Renderer* sdlRenderer) const;
  SDL_Texture* EnsureBlackTexture(SDL_Renderer* sdlRenderer) const;

  mutable SDL_Texture* scene_texture_ = nullptr;
  mutable SDL_Texture* post_scene_texture_ = nullptr;
  mutable SDL_Texture* bloom_tex_a_ = nullptr;
  mutable SDL_Texture* bloom_tex_b_ = nullptr;
  mutable SDL_GPUDevice* bloom_gpu_device_ = nullptr;
  mutable SDL_GPUTexture* bloom_gpu_tex_a_ = nullptr;
  mutable SDL_GPUTexture* bloom_gpu_tex_b_ = nullptr;
  mutable SDL_Texture* white_texture_ = nullptr;
  mutable SDL_Texture* black_texture_ = nullptr;
  mutable int bloom_width_ = 0;
  mutable int bloom_height_ = 0;
  MaterialRegistry* material_registry_ = nullptr;
  mutable std::vector<SDL_Vertex> batch_verts_;
  mutable std::vector<int> batch_indices_;
  std::vector<RenderPassCallback> post_scene_passes_;
  int logical_width_ = 0;
  int logical_height_ = 0;
  int target_width_ = 0;
  int target_height_ = 0;
  int software_backbuffer_width_ = 0;
  int software_backbuffer_height_ = 0;
  bool is_software_renderer_ = false;
  float render_scale_x_ = 1.0F;
  float render_scale_y_ = 1.0F;
#ifdef OCTARINE_PROFILING
  mutable RenderFrameStats frame_stats_{};
#endif
};
