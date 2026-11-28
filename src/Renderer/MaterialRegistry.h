#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class AssetManager;

struct ShaderLoadOptions {
  std::string path{};             // Stem or explicit path, e.g. "shaders/palette_flash"
  std::uint32_t numSamplers = 1;  // Total fragment samplers (1 primary + K extra)
  std::uint32_t numUniformBuffers = 1;
  std::string entrypoint{};  // Empty = auto ("main0" for MSL, "main" for SPIR-V/DXIL)
};

class MaterialRegistry {
 public:
  using ShaderHandle = std::uint16_t;
  using MaterialId = std::uint8_t;

  static constexpr MaterialId kDefaultMaterialId = 0;
  static constexpr std::size_t kMaxMaterials = 256;    // Slot 0 reserved for default pipeline; 1..255 usable
  static constexpr std::size_t kMaxExtraSamplers = 4;  // Slots 0..3 -> shader sampler bindings 1..4
  static constexpr std::size_t kMaxUniformBytes = 64;  // 4x vec4 (64 bytes, 16-byte aligned)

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

  // Binds an extra sampler texture at extraSlotIndex (0..3 -> shader sampler slot 1..4).
  bool SetMaterialTexture(MaterialId id, std::uint32_t extraSlotIndex, const std::string& textureAssetId,
                          SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST);

  // Zero-allocation uniform writers into the 64-byte inline uniform buffer (slot 0).
  bool SetUniformFloat(MaterialId id, std::uint32_t byteOffset, float v0) noexcept;
  bool SetUniformVec2(MaterialId id, std::uint32_t byteOffset, float x, float y) noexcept;
  bool SetUniformVec4(MaterialId id, std::uint32_t byteOffset, float x, float y, float z, float w) noexcept;
  bool SetUniformBytes(MaterialId id, std::uint32_t byteOffset, const void* data, std::uint32_t size) noexcept;
  [[nodiscard]] const std::uint8_t* GetUniformBytes(MaterialId id, std::uint32_t* outSize = nullptr) const noexcept;

  // Called by GeometryBatcher::Flush / SetMaterial and Renderer::CompositeSceneToWindow.
  // Lazily builds/rebuilds SDL_GPURenderState if textures hot-reloaded, pushes dirty uniforms,
  // and calls SDL_SetGPURenderState. No-op when IsGpuSupported() is false.
  void BindMaterial(SDL_Renderer* renderer, MaterialId id);
  void ResetMaterial(SDL_Renderer* renderer) noexcept;

 private:
  struct ShaderEntry {
    std::string id{};
    ShaderLoadOptions options{};
    SDL_GPUShader* gpuShader = nullptr;
    bool valid = false;
  };

  struct ExtraSamplerBindingSpec {
    std::string textureAssetId{};
    SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST;
    bool active = false;
  };

  struct alignas(16) MaterialSlot {
    alignas(16) std::array<std::uint8_t, kMaxUniformBytes> uniformData{};
    std::array<ExtraSamplerBindingSpec, kMaxExtraSamplers> extraSamplers{};
    SDL_GPURenderState* gpuRenderState = nullptr;
    std::uint64_t boundTextureGen = 0;
    std::uint32_t uniformSize = 0;
    std::uint32_t extraSamplerCount = 0;
    ShaderHandle shaderHandle = 0;
    bool inUse = false;
    bool stateDirty = true;
    bool uniformDirty = false;
  };

  ShaderHandle RegisterShaderEntry(const std::string& shaderId, ShaderLoadOptions effectiveOpts,
                                   SDL_GPUShader* gpuShader);
  [[nodiscard]] SDL_GPUShader* CreateGpuShaderFromCandidates(const std::string& shaderId,
                                                             const ShaderLoadOptions& effectiveOpts) const;
  bool CollectExtraSamplerBindings(const MaterialSlot& slot,
                                   std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers>& bindings);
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
  std::array<MaterialSlot, kMaxMaterials> materials_{};
  MaterialId active_material_id_ = kDefaultMaterialId;
  MaterialId post_process_material_id_ = kDefaultMaterialId;
};
