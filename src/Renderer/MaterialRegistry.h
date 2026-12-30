#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Renderer/MaterialPlan.h"
#include "Renderer/ShaderReflection.h"

class AssetManager;

struct ShaderLoadOptions {
  std::string path{};                                // Stem or explicit path, e.g. "shaders/palette_flash"
  std::optional<std::uint32_t> numSamplers{};        // Total fragment samplers (nullopt = auto from .shader.json or 1)
  std::optional<std::uint32_t> numUniformBuffers{};  // Fragment UBO count (nullopt = auto from .shader.json or 1)
  std::string entrypoint{};  // Empty = auto (from .shader.json, else "main0" for MSL, "main" for SPIR-V/DXIL)
};

class MaterialRegistry {
 public:
  using ShaderHandle = std::uint16_t;
  using MaterialId = std::uint8_t;

  static constexpr MaterialId kDefaultMaterialId = 0;
  static constexpr std::size_t kMaxMaterials = 256;  // Slot 0 reserved for default pipeline; 1..255 usable
  static constexpr std::size_t kMaxExtraSamplers = kMaterialMaxExtraSamplers;
  static constexpr std::size_t kMaxUniformBytes = kMaterialMaxUniformBytes;

  MaterialRegistry() = default;
  explicit MaterialRegistry(SDL_Renderer* renderer, AssetManager* assets) noexcept;
  ~MaterialRegistry();

  MaterialRegistry(const MaterialRegistry&) = delete;
  MaterialRegistry& operator=(const MaterialRegistry&) = delete;
  MaterialRegistry(MaterialRegistry&& other) noexcept;
  MaterialRegistry& operator=(MaterialRegistry&& other) noexcept;

  void Init(SDL_Renderer* renderer, AssetManager* assets) noexcept;
  void Shutdown() noexcept;
  void DestroyAll() noexcept;

  // True when backed by a live SDL_GPUDevice (SDL_GetGPURendererDevice(renderer_) != nullptr).
  [[nodiscard]] bool IsGpuSupported() const noexcept { return gpu_device_ != nullptr; }
  [[nodiscard]] SDL_GPUDevice* GpuDevice() const noexcept { return gpu_device_; }

  // Loads or returns an already-loaded fragment shader by logical shaderId.
  // In headless/non-GPU fallback mode, validates file existence (when assets != nullptr) and
  // returns a non-zero stub ShaderHandle so material creation remains testable.
  ShaderHandle LoadShader(const std::string& shaderId, const ShaderLoadOptions& opts);
  ShaderHandle LoadShader(const std::string& shaderId, const std::string& path);
  [[nodiscard]] ShaderHandle FindShader(const std::string& shaderId) const noexcept;
  [[nodiscard]] const ShaderReflection* GetShaderReflection(ShaderHandle shader) const noexcept;
  [[nodiscard]] const ShaderReflection* GetMaterialReflection(MaterialId id) const noexcept;
  [[nodiscard]] std::size_t GetShaderCount() const noexcept { return shaders_.size(); }

  struct ShaderWatchInfo {
    std::string id{};
    std::string stemPath{};
    std::string sourcePath{};
    std::string metaPath{};
    std::string binaryPath{};
  };
  [[nodiscard]] std::optional<ShaderWatchInfo> GetShaderWatchInfo(ShaderHandle shader) const;

  // Reloads a previously loaded shader from disk/AssetManager. Only swaps the GPU handle and
  // reflection on success, preserving matching uniform fields by (name, type) across active
  // materials and marking their SDL_GPURenderState dirty.
  bool ReloadShader(ShaderHandle shader);
  bool ReloadShader(const std::string& shaderId);

  // Allocates a material slot in [1..255]. Returns 0 on capacity exhaustion or invalid shader.
  MaterialId CreateMaterial(ShaderHandle shader);
  MaterialId CreateMaterial(const std::string& shaderId);
  MaterialId CloneMaterial(MaterialId sourceId);
  bool DestroyMaterial(MaterialId id) noexcept;
  [[nodiscard]] bool IsValidMaterial(MaterialId id) const noexcept;
  [[nodiscard]] ShaderHandle GetMaterialShader(MaterialId id) const noexcept;

  // Clears scene-created materials (custom materials 1..255), resets post_process_material_id_ = 0,
  // and resets active GPU state.
  void ClearMaterials() noexcept;

  // Fullscreen post-process material ID (0 = disabled). Owned by MaterialRegistry so both
  // MaterialsModuleLuaBinding (via Registry::Get<MaterialRegistry>()) and Renderer (via material_registry_)
  // access the same state without needing Renderer* in EngineContext or LuaBindingContext.
  void SetPostProcessMaterial(MaterialId id) noexcept { post_process_material_id_ = id; }
  [[nodiscard]] MaterialId GetPostProcessMaterial() const noexcept { return post_process_material_id_; }

  // World-only post-process pass executed inside Renderer::DrawQueue right before the first
  // render command whose layer exceeds `maxWorldLayer` (leaving HUD/UI layers untouched).
  void SetWorldPostProcess(MaterialId id, unsigned int maxWorldLayer = 97U) noexcept;
  [[nodiscard]] MaterialId GetWorldPostProcessMaterial() const noexcept { return world_post_material_id_; }
  [[nodiscard]] unsigned int GetWorldPostProcessMaxLayer() const noexcept { return world_post_max_layer_; }

  static constexpr float kMinBloomResolutionScale = 0.125F;
  static constexpr float kMaxBloomResolutionScale = 1.0F;
  static constexpr float kDefaultBloomResolutionScale = 0.5F;
  [[nodiscard]] static float SanitizeBloomScale(float scale) noexcept;

  struct BloomConfig {
    MaterialId extractMat = kDefaultMaterialId;
    MaterialId blurHMat = kDefaultMaterialId;
    MaterialId blurVMat = kDefaultMaterialId;
    MaterialId compositeMat = kDefaultMaterialId;
    unsigned int maxWorldLayer = 97U;
    float resolutionScale = kDefaultBloomResolutionScale;
    bool enabled = false;
    bool fuseWithWorldPost = false;
    std::uint8_t worldPostBloomSlot = 0U;
  };
  void SetBloomConfig(const BloomConfig& cfg) noexcept;
  void SetBloomEnabled(bool enabled) noexcept;
  [[nodiscard]] const BloomConfig& GetBloomConfig() const noexcept { return bloom_config_; }
  [[nodiscard]] bool HasBloomFilterStages() const noexcept {
    return bloom_config_.extractMat != kDefaultMaterialId && bloom_config_.blurHMat != kDefaultMaterialId &&
           bloom_config_.blurVMat != kDefaultMaterialId;
  }
  [[nodiscard]] bool IsBloomFusedWithWorldPost() const noexcept {
    return bloom_config_.fuseWithWorldPost && world_post_material_id_ != kDefaultMaterialId;
  }
  [[nodiscard]] bool IsBloomConfigured() const noexcept {
    const bool hasComposite = (bloom_config_.compositeMat != kDefaultMaterialId) || IsBloomFusedWithWorldPost();
    return bloom_config_.enabled && HasBloomFilterStages() && hasComposite;
  }

  // Binds an extra sampler texture at extraSlotIndex (0..3 -> shader sampler slot 1..4).
  bool SetMaterialTexture(MaterialId id, std::uint32_t extraSlotIndex, const std::string& textureAssetId,
                          SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST);
  bool SetMaterialRawTexture(MaterialId id, std::uint32_t extraSlotIndex, SDL_Texture* rawTexture,
                             SDL_ScaleMode scaleMode = SDL_SCALEMODE_LINEAR) noexcept;
  bool ClearMaterialTexture(MaterialId id, std::uint32_t extraSlotIndex) noexcept;
  void InvalidateRawTexture(SDL_Texture* rawTexture) noexcept;

  // Zero-allocation uniform writers into the 256-byte inline uniform buffer (slot 0).
  bool SetUniformFloat(MaterialId id, std::uint32_t byteOffset, float v0) noexcept;
  bool SetUniformVec2(MaterialId id, std::uint32_t byteOffset, float x, float y) noexcept;
  bool SetUniformVec4(MaterialId id, std::uint32_t byteOffset, float x, float y, float z, float w) noexcept;
  bool SetUniformBytes(MaterialId id, std::uint32_t byteOffset, const void* data, std::uint32_t size) noexcept;
  [[nodiscard]] const std::uint8_t* GetUniformBytes(MaterialId id, std::uint32_t* outSize = nullptr) const noexcept;

  // Reflection-driven, type-checked parameter setters by field/sampler name.
  // Returns false and logs a once-per-(shaderId, name) throttled warning on mismatch.
  bool SetParamFloat(MaterialId id, std::string_view name, float v0) noexcept;
  bool SetParamVec2(MaterialId id, std::string_view name, float x, float y) noexcept;
  bool SetParamVec4(MaterialId id, std::string_view name, float x, float y, float z, float w) noexcept;
  bool SetParamInt(MaterialId id, std::string_view name, std::int32_t v0) noexcept;
  bool SetParamIVec2(MaterialId id, std::string_view name, std::int32_t x, std::int32_t y) noexcept;
  bool SetParamIVec4(MaterialId id, std::string_view name, std::int32_t x, std::int32_t y, std::int32_t z,
                     std::int32_t w) noexcept;
  bool SetParamUint(MaterialId id, std::string_view name, std::uint32_t v0) noexcept;
  bool SetParamUVec2(MaterialId id, std::string_view name, std::uint32_t x, std::uint32_t y) noexcept;
  bool SetParamUVec4(MaterialId id, std::string_view name, std::uint32_t x, std::uint32_t y, std::uint32_t z,
                     std::uint32_t w) noexcept;
  bool SetParamMat4(MaterialId id, std::string_view name, const float* m16) noexcept;
  bool SetParamTexture(MaterialId id, std::string_view name, const std::string& textureAssetId,
                       SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST);

  // Pure-CPU material and shader load planning (callable headlessly without GPU/SDL context).
  // Both headless validation and live GPU registration route through these exact builders.
  [[nodiscard]] MaterialPlan PlanMaterial(MaterialId id) const;
  [[nodiscard]] ShaderCreatePlan PlanShaderLoad(
      const std::string& shaderId, const ShaderLoadOptions& opts,
      MaterialShaderFormat supportedFormats = MaterialShaderFormat::Invalid) const;

  // Called by GeometryBatcher::Flush / SetMaterial and Renderer::CompositeSceneToWindow.
  // Lazily builds/rebuilds SDL_GPURenderState if textures hot-reloaded, pushes dirty uniforms,
  // and calls SDL_SetGPURenderState. No-op when IsGpuSupported() is false.
  void BindMaterial(SDL_Renderer* renderer, MaterialId id);
  void ResetMaterial(SDL_Renderer* renderer) noexcept;

#ifdef OCTARINE_PROFILING
  struct FrameStats {
    std::uint64_t gpuStateBinds = 0;
    std::uint64_t gpuStateRebuilds = 0;
    std::uint64_t uboUploads = 0;
    std::uint64_t uboUploadBytes = 0;
  };
  void ResetFrameStats() noexcept { frame_stats_ = FrameStats{}; }
  [[nodiscard]] const FrameStats& GetFrameStats() const noexcept { return frame_stats_; }
#endif

 private:
  struct ShaderEntry {
    std::string id{};
    ShaderLoadOptions options{};
    std::optional<ShaderReflection> reflection{};
    std::string resolvedMetaPath{};
    std::string resolvedBinaryPath{};
    SDL_GPUShader* gpuShader = nullptr;
    std::uint64_t generation = 0;
    std::uint32_t effectiveSamplers = 1;
    std::uint32_t effectiveUniformBuffers = 1;
    bool valid = false;
  };

  struct ExtraSamplerBindingSpec {
    std::string textureAssetId{};
    SDL_Texture* rawTexture = nullptr;
    SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST;
    bool active = false;
  };

  struct alignas(16) MaterialSlot {
    MaterialUniformBuffer uniforms{};
    std::array<ExtraSamplerBindingSpec, kMaxExtraSamplers> extraSamplers{};
    SDL_GPURenderState* gpuRenderState = nullptr;
    std::uint64_t boundTextureGen = 0;
    std::uint32_t extraSamplerCount = 0;
    ShaderHandle shaderHandle = 0;
    bool inUse = false;
    bool stateDirty = true;
    bool hasAssetSampler = false;
  };

  ShaderHandle RegisterShaderEntry(const std::string& shaderId, ShaderLoadOptions effectiveOpts,
                                   std::optional<ShaderReflection> reflection, const ShaderCreatePlan& plan,
                                   std::string metaPath, std::string binaryPath, SDL_GPUShader* gpuShader);
  [[nodiscard]] SDL_GPUShader* CreateGpuShaderFromPlan(const std::string& shaderId,
                                                       const ShaderLoadOptions& effectiveOpts,
                                                       const ShaderReflection* reflection, const ShaderCreatePlan& plan,
                                                       std::string& outResolvedPath) const;
  [[nodiscard]] MaterialPlan BuildMaterialPlanForSlot(const MaterialSlot& slot, bool requireGpuShader) const;
  bool WriteReflectedParam(MaterialId id, std::string_view name, ShaderUniformType expectedType, const void* data,
                           std::uint32_t size) noexcept;
  void WarnParamOnce(const std::string& shaderId, std::string_view name, const std::string& detail) const noexcept;
  void PreserveUniformsAcrossReload(ShaderHandle handle, const std::optional<ShaderReflection>& oldRefl,
                                    const std::optional<ShaderReflection>& newRefl) noexcept;
  void SwapReloadedGpuShader(ShaderHandle shader, ShaderEntry& entry, SDL_GPUShader* newGpuShader) noexcept;
  bool CollectExtraSamplerBindings(const MaterialSlot& slot, const MaterialPlan& plan,
                                   std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers>& bindings);
  void ClearRawTextureSlotIfSet(MaterialId id, std::uint32_t extraSlotIndex) noexcept;
  void ReleaseMaterialGpuState(MaterialSlot& slot) noexcept;
  bool RebuildMaterialGpuState(SDL_Renderer* renderer, MaterialSlot& slot);
  SDL_GPUSampler* GetOrCreateSampler(SDL_ScaleMode scaleMode);

  SDL_Renderer* renderer_ = nullptr;
  SDL_GPUDevice* gpu_device_ = nullptr;
  AssetManager* assets_ = nullptr;
  SDL_GPUSampler* nearest_sampler_ = nullptr;
  SDL_GPUSampler* linear_sampler_ = nullptr;
  std::vector<ShaderEntry> shaders_{};
  std::unordered_map<std::string, ShaderHandle> shader_by_id_{};
  mutable std::unordered_set<std::string> warned_params_{};
  std::array<MaterialSlot, kMaxMaterials> materials_{};
  MaterialId active_material_id_ = kDefaultMaterialId;
  MaterialId post_process_material_id_ = kDefaultMaterialId;
  MaterialId world_post_material_id_ = kDefaultMaterialId;
  unsigned int world_post_max_layer_ = 97U;
  BloomConfig bloom_config_{};
#ifdef OCTARINE_PROFILING
  FrameStats frame_stats_{};
#endif
};
