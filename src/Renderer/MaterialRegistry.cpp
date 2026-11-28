#include "Renderer/MaterialRegistry.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <optional>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SdlFileReader.h"
#include "General/Logger.h"

namespace {

std::uint32_t RoundUpTo16(const std::uint32_t bytes) noexcept {
  if (bytes == 0U) return 0U;
  return (bytes + 15U) & ~15U;
}

struct ResolvedShaderBytes {
  std::string bytes{};
  std::string resolvedPath{};
  SDL_GPUShaderFormat format = SDL_GPU_SHADERFORMAT_INVALID;
};

SDL_GPUShaderFormat DetectShaderFormatByPath(const std::string& path) noexcept {
  if (path.ends_with(".msl")) return SDL_GPU_SHADERFORMAT_MSL;
  if (path.ends_with(".metallib")) return SDL_GPU_SHADERFORMAT_METALLIB;
  if (path.ends_with(".spv")) return SDL_GPU_SHADERFORMAT_SPIRV;
  if (path.ends_with(".dxil")) return SDL_GPU_SHADERFORMAT_DXIL;
  return SDL_GPU_SHADERFORMAT_INVALID;
}

std::string ResolveCandidatePath(const std::string& rawCandidate, const AssetManager* assets) {
  if (rawCandidate.empty()) return {};
  if (assets != nullptr && (!assets->GetBasePath().empty() || assets->GetAssetPak() != nullptr)) {
    const std::string full = assets->GetFullPath(rawCandidate);
    if (!full.empty()) return full;
  }
  return rawCandidate;
}

bool ProbeShaderFileExists(const std::string& candidate, const AssetManager* assets) {
  const std::string resolved = ResolveCandidatePath(candidate, assets);
  if (resolved.empty()) return false;
  SDL_IOStream* io = (assets != nullptr) ? assets->OpenAssetIO(resolved) : SDL_IOFromFile(resolved.c_str(), "rb");
  if (io != nullptr) {
    SDL_CloseIO(io);
    return true;
  }
  std::error_code ec;
  return std::filesystem::is_regular_file(resolved, ec);
}

std::optional<std::string> ReadShaderBytesIfPresent(const std::string& candidate, const AssetManager* assets,
                                                    std::string& outResolvedPath) {
  const std::string resolved = ResolveCandidatePath(candidate, assets);
  if (resolved.empty()) return std::nullopt;
  SDL_IOStream* io = (assets != nullptr) ? assets->OpenAssetIO(resolved) : SDL_IOFromFile(resolved.c_str(), "rb");
  if (io == nullptr) {
    if (assets != nullptr && std::filesystem::path(candidate).is_relative()) {
      io = SDL_IOFromFile(candidate.c_str(), "rb");
      if (io != nullptr) {
        outResolvedPath = candidate;
      }
    }
    if (io == nullptr) return std::nullopt;
  } else {
    outResolvedPath = resolved;
  }
  std::size_t size = 0;
  void* data = SDL_LoadFile_IO(io, &size, true);
  if (data == nullptr) return std::nullopt;
  std::string out(static_cast<const char*>(data), size);
  SDL_free(data);
  return out;
}

std::vector<std::pair<std::string, SDL_GPUShaderFormat>> BuildCandidateList(
    const std::string& rawPath, const SDL_GPUShaderFormat supportedFormats) {
  std::vector<std::pair<std::string, SDL_GPUShaderFormat>> list;
  const SDL_GPUShaderFormat explicitFmt = DetectShaderFormatByPath(rawPath);
  if (explicitFmt != SDL_GPU_SHADERFORMAT_INVALID &&
      (supportedFormats == SDL_GPU_SHADERFORMAT_INVALID || (supportedFormats & explicitFmt) != 0U)) {
    list.emplace_back(rawPath, explicitFmt);
  }

  std::string stem = rawPath;
  for (const char* suffix : {".frag.msl", ".frag.metallib", ".frag.spv", ".frag.dxil", ".frag.glsl", ".msl",
                             ".metallib", ".spv", ".dxil", ".glsl"}) {
    const std::string_view sv(suffix);
    if (stem.size() > sv.size() && stem.ends_with(sv)) {
      stem.resize(stem.size() - sv.size());
      break;
    }
  }

  auto addIfSupported = [&](const SDL_GPUShaderFormat fmt, const char* ext1, const char* ext2) {
    if (supportedFormats == SDL_GPU_SHADERFORMAT_INVALID || (supportedFormats & fmt) != 0U) {
      list.emplace_back(stem + ext1, fmt);
      list.emplace_back(stem + ext2, fmt);
    }
  };

  addIfSupported(SDL_GPU_SHADERFORMAT_MSL, ".frag.msl", ".msl");
  addIfSupported(SDL_GPU_SHADERFORMAT_METALLIB, ".frag.metallib", ".metallib");
  addIfSupported(SDL_GPU_SHADERFORMAT_SPIRV, ".frag.spv", ".spv");
  addIfSupported(SDL_GPU_SHADERFORMAT_DXIL, ".frag.dxil", ".dxil");
  return list;
}

const char* ResolveEntrypoint(const ShaderLoadOptions& opts, const SDL_GPUShaderFormat format) noexcept {
  if (!opts.entrypoint.empty()) {
    return opts.entrypoint.c_str();
  }
  if (format == SDL_GPU_SHADERFORMAT_MSL || format == SDL_GPU_SHADERFORMAT_METALLIB) {
    return "main0";
  }
  return "main";
}

void ProbeFallbackShaderFiles(const std::string& path, const AssetManager* assets) {
  if (assets == nullptr || assets->GetBasePath().empty()) return;
  const auto candidates = BuildCandidateList(path, SDL_GPU_SHADERFORMAT_INVALID);
  for (const auto& [candPath, _] : candidates) {
    if (ProbeShaderFileExists(candPath, assets) || ProbeShaderFileExists(candPath, nullptr)) {
      return;
    }
  }
  Logger::Warn("MaterialRegistry::LoadShader (fallback): no shader artifact found for '" + path +
               "'; registering stub handle.");
}

std::optional<ResolvedShaderBytes> ResolveFirstMatchingShader(const std::string& path,
                                                              const SDL_GPUShaderFormat supported,
                                                              const AssetManager* assets) {
  const auto candidates = BuildCandidateList(path, supported);
  for (const auto& [candPath, fmt] : candidates) {
    std::string fullResolved{};
    if (auto bytes = ReadShaderBytesIfPresent(candPath, assets, fullResolved); bytes && !bytes->empty()) {
      return ResolvedShaderBytes{std::move(*bytes), std::move(fullResolved), fmt};
    }
  }
  return std::nullopt;
}

}  // namespace

MaterialRegistry::MaterialRegistry(SDL_Renderer* renderer, AssetManager* assets) noexcept { Init(renderer, assets); }

MaterialRegistry::~MaterialRegistry() { Shutdown(); }

MaterialRegistry::MaterialRegistry(MaterialRegistry&& other) noexcept { *this = std::move(other); }

MaterialRegistry& MaterialRegistry::operator=(MaterialRegistry&& other) noexcept {
  if (this != &other) {
    Shutdown();
    renderer_ = std::exchange(other.renderer_, nullptr);
    gpu_device_ = std::exchange(other.gpu_device_, nullptr);
    assets_ = std::exchange(other.assets_, nullptr);
    nearest_sampler_ = std::exchange(other.nearest_sampler_, nullptr);
    linear_sampler_ = std::exchange(other.linear_sampler_, nullptr);
    shaders_ = std::move(other.shaders_);
    shader_by_id_ = std::move(other.shader_by_id_);
    materials_ = std::move(other.materials_);
    active_material_id_ = std::exchange(other.active_material_id_, kDefaultMaterialId);
    post_process_material_id_ = std::exchange(other.post_process_material_id_, kDefaultMaterialId);
  }
  return *this;
}

void MaterialRegistry::Init(SDL_Renderer* renderer, AssetManager* assets) noexcept {
  Shutdown();
  renderer_ = renderer;
  assets_ = assets;
  gpu_device_ = (renderer_ != nullptr) ? SDL_GetGPURendererDevice(renderer_) : nullptr;
}

void MaterialRegistry::Shutdown() noexcept { DestroyAll(); }

void MaterialRegistry::DestroyAll() noexcept {
  ClearMaterials();
  if (gpu_device_ != nullptr) {
    for (auto& sh : shaders_) {
      if (sh.gpuShader != nullptr) {
        SDL_ReleaseGPUShader(gpu_device_, sh.gpuShader);
        sh.gpuShader = nullptr;
      }
    }
    if (nearest_sampler_ != nullptr) {
      SDL_ReleaseGPUSampler(gpu_device_, nearest_sampler_);
      nearest_sampler_ = nullptr;
    }
    if (linear_sampler_ != nullptr) {
      SDL_ReleaseGPUSampler(gpu_device_, linear_sampler_);
      linear_sampler_ = nullptr;
    }
  }
  shaders_.clear();
  shader_by_id_.clear();
  active_material_id_ = kDefaultMaterialId;
  post_process_material_id_ = kDefaultMaterialId;
}

MaterialRegistry::ShaderHandle MaterialRegistry::LoadShader(const std::string& shaderId, const std::string& path) {
  ShaderLoadOptions opts{};
  opts.path = path;
  return LoadShader(shaderId, opts);
}

MaterialRegistry::ShaderHandle MaterialRegistry::RegisterShaderEntry(const std::string& shaderId,
                                                                     ShaderLoadOptions effectiveOpts,
                                                                     SDL_GPUShader* gpuShader) {
  ShaderEntry entry{};
  entry.id = shaderId;
  entry.options = std::move(effectiveOpts);
  entry.gpuShader = gpuShader;
  entry.valid = true;
  shaders_.push_back(std::move(entry));
  const auto handle = static_cast<ShaderHandle>(shaders_.size());
  shader_by_id_.emplace(shaderId, handle);
  return handle;
}

SDL_GPUShader* MaterialRegistry::CreateGpuShaderFromCandidates(const std::string& shaderId,
                                                               const ShaderLoadOptions& effectiveOpts) const {
  const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(gpu_device_);
  const auto resolved = ResolveFirstMatchingShader(effectiveOpts.path, supported, assets_);
  if (!resolved.has_value()) {
    Logger::Error("MaterialRegistry::LoadShader: failed to load shader binary for '" + shaderId + "' (path '" +
                  effectiveOpts.path + "')");
    return nullptr;
  }

  SDL_GPUShaderCreateInfo createInfo{};
  createInfo.code_size = resolved->bytes.size();
  createInfo.code = reinterpret_cast<const Uint8*>(resolved->bytes.data());
  createInfo.entrypoint = ResolveEntrypoint(effectiveOpts, resolved->format);
  createInfo.format = resolved->format;
  createInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
  createInfo.num_samplers = effectiveOpts.numSamplers;
  createInfo.num_storage_textures = 0;
  createInfo.num_storage_buffers = 0;
  createInfo.num_uniform_buffers = effectiveOpts.numUniformBuffers;

  SDL_GPUShader* gpuShader = SDL_CreateGPUShader(gpu_device_, &createInfo);
  if (gpuShader == nullptr) {
    Logger::Error("MaterialRegistry::LoadShader: SDL_CreateGPUShader failed for '" + shaderId + "' (" +
                  resolved->resolvedPath + "): " + std::string(SDL_GetError()));
  }
  return gpuShader;
}

MaterialRegistry::ShaderHandle MaterialRegistry::LoadShader(const std::string& shaderId,
                                                            const ShaderLoadOptions& opts) {
  if (shaderId.empty()) {
    Logger::Warn("MaterialRegistry::LoadShader: empty shaderId rejected.");
    return 0;
  }
  if (const auto existing = FindShader(shaderId); existing != 0) {
    return existing;
  }

  ShaderLoadOptions effectiveOpts = opts;
  if (effectiveOpts.path.empty()) {
    effectiveOpts.path = "shaders/" + shaderId;
  }
  effectiveOpts.numSamplers = std::max(1U, effectiveOpts.numSamplers);

  if (gpu_device_ == nullptr) {
    // Headless or non-GPU fallback mode: validate existence when assets_ is wired,
    // or accept as a stub handle for pure unit tests.
    ProbeFallbackShaderFiles(effectiveOpts.path, assets_);
    return RegisterShaderEntry(shaderId, std::move(effectiveOpts), nullptr);
  }

  SDL_GPUShader* gpuShader = CreateGpuShaderFromCandidates(shaderId, effectiveOpts);
  if (gpuShader == nullptr) {
    return 0;
  }
  return RegisterShaderEntry(shaderId, std::move(effectiveOpts), gpuShader);
}

MaterialRegistry::ShaderHandle MaterialRegistry::FindShader(const std::string& shaderId) const noexcept {
  const auto it = shader_by_id_.find(shaderId);
  return (it != shader_by_id_.end()) ? it->second : 0;
}

MaterialRegistry::MaterialId MaterialRegistry::CreateMaterial(const std::string& shaderId) {
  return CreateMaterial(FindShader(shaderId));
}

MaterialRegistry::MaterialId MaterialRegistry::CreateMaterial(const ShaderHandle shader) {
  if (shader == 0 || shader > shaders_.size() || !shaders_[shader - 1].valid) {
    Logger::Warn("MaterialRegistry::CreateMaterial: invalid shader handle " + std::to_string(shader));
    return kDefaultMaterialId;
  }

  for (std::size_t idx = 1; idx < kMaxMaterials; ++idx) {
    if (!materials_[idx].inUse) {
      MaterialSlot& slot = materials_[idx];
      slot = MaterialSlot{};
      slot.shaderHandle = shader;
      slot.inUse = true;
      slot.stateDirty = true;
      slot.uniformDirty = false;
      return static_cast<MaterialId>(idx);
    }
  }

  Logger::Warn("MaterialRegistry::CreateMaterial: material capacity (255) exhausted.");
  return kDefaultMaterialId;
}

MaterialRegistry::MaterialId MaterialRegistry::CloneMaterial(const MaterialId sourceId) {
  if (!IsValidMaterial(sourceId)) {
    return kDefaultMaterialId;
  }
  const MaterialSlot& src = materials_[sourceId];
  const MaterialId newId = CreateMaterial(src.shaderHandle);
  if (newId == kDefaultMaterialId) {
    return kDefaultMaterialId;
  }
  MaterialSlot& dst = materials_[newId];
  dst.uniformData = src.uniformData;
  dst.uniformSize = src.uniformSize;
  dst.extraSamplers = src.extraSamplers;
  dst.extraSamplerCount = src.extraSamplerCount;
  dst.stateDirty = true;
  dst.uniformDirty = (dst.uniformSize > 0U);
  return newId;
}

bool MaterialRegistry::DestroyMaterial(const MaterialId id) noexcept {
  if (id == kDefaultMaterialId || !materials_[id].inUse) {
    return false;
  }
  if (active_material_id_ == id && renderer_ != nullptr) {
    ResetMaterial(renderer_);
  }
  if (post_process_material_id_ == id) {
    post_process_material_id_ = kDefaultMaterialId;
  }
  ReleaseMaterialGpuState(materials_[id]);
  materials_[id] = MaterialSlot{};
  return true;
}

bool MaterialRegistry::IsValidMaterial(const MaterialId id) const noexcept {
  return id != kDefaultMaterialId && materials_[id].inUse;
}

MaterialRegistry::ShaderHandle MaterialRegistry::GetMaterialShader(const MaterialId id) const noexcept {
  return IsValidMaterial(id) ? materials_[id].shaderHandle : 0;
}

void MaterialRegistry::ClearMaterials() noexcept {
  if (renderer_ != nullptr) {
    ResetMaterial(renderer_);
  }
  for (std::size_t idx = 1; idx < kMaxMaterials; ++idx) {
    if (materials_[idx].inUse) {
      ReleaseMaterialGpuState(materials_[idx]);
      materials_[idx] = MaterialSlot{};
    }
  }
  active_material_id_ = kDefaultMaterialId;
  post_process_material_id_ = kDefaultMaterialId;
}

bool MaterialRegistry::SetMaterialTexture(const MaterialId id, const std::uint32_t extraSlotIndex,
                                          const std::string& textureAssetId, const SDL_ScaleMode scaleMode) {
  if (!IsValidMaterial(id) || extraSlotIndex >= kMaxExtraSamplers) {
    return false;
  }
  MaterialSlot& slot = materials_[id];
  ExtraSamplerBindingSpec& spec = slot.extraSamplers[extraSlotIndex];
  spec.textureAssetId = textureAssetId;
  spec.scaleMode = scaleMode;
  spec.active = !textureAssetId.empty();

  std::uint32_t maxCount = 0;
  for (std::uint32_t i = 0; i < kMaxExtraSamplers; ++i) {
    if (slot.extraSamplers[i].active) {
      maxCount = i + 1U;
    }
  }
  slot.extraSamplerCount = maxCount;
  slot.stateDirty = true;
  return true;
}

bool MaterialRegistry::SetUniformFloat(const MaterialId id, const std::uint32_t byteOffset, const float v0) noexcept {
  if ((byteOffset % 4U) != 0U) return false;
  return SetUniformBytes(id, byteOffset, &v0, sizeof(float));
}

bool MaterialRegistry::SetUniformVec2(const MaterialId id, const std::uint32_t byteOffset, const float x,
                                      const float y) noexcept {
  if ((byteOffset % 8U) != 0U) return false;
  const float vals[2] = {x, y};
  return SetUniformBytes(id, byteOffset, vals, sizeof(vals));
}

bool MaterialRegistry::SetUniformVec4(const MaterialId id, const std::uint32_t byteOffset, const float x, const float y,
                                      const float z, const float w) noexcept {
  if ((byteOffset % 16U) != 0U) return false;
  const float vals[4] = {x, y, z, w};
  return SetUniformBytes(id, byteOffset, vals, sizeof(vals));
}

bool MaterialRegistry::SetUniformBytes(const MaterialId id, const std::uint32_t byteOffset, const void* data,
                                       const std::uint32_t size) noexcept {
  if (!IsValidMaterial(id) || data == nullptr || size == 0U) return false;
  if (byteOffset > kMaxUniformBytes || size > (kMaxUniformBytes - byteOffset)) return false;

  MaterialSlot& slot = materials_[id];
  const std::uint32_t requiredAlignedSize = RoundUpTo16(byteOffset + size);
  const bool sizeExpanded = requiredAlignedSize > slot.uniformSize;
  if (sizeExpanded) {
    slot.uniformSize = requiredAlignedSize;
  }

  std::uint8_t* dst = slot.uniformData.data() + byteOffset;
  if (std::memcmp(dst, data, size) != 0 || sizeExpanded) {
    std::memcpy(dst, data, size);
    slot.uniformDirty = true;
  }
  return true;
}

const std::uint8_t* MaterialRegistry::GetUniformBytes(const MaterialId id, std::uint32_t* outSize) const noexcept {
  if (!IsValidMaterial(id)) {
    if (outSize != nullptr) *outSize = 0U;
    return nullptr;
  }
  const MaterialSlot& slot = materials_[id];
  if (outSize != nullptr) *outSize = slot.uniformSize;
  return slot.uniformData.data();
}

void MaterialRegistry::ReleaseMaterialGpuState(MaterialSlot& slot) noexcept {
  if (slot.gpuRenderState != nullptr) {
    SDL_DestroyGPURenderState(slot.gpuRenderState);
    slot.gpuRenderState = nullptr;
  }
  slot.stateDirty = true;
}

SDL_GPUSampler* MaterialRegistry::GetOrCreateSampler(const SDL_ScaleMode scaleMode) {
  if (gpu_device_ == nullptr) return nullptr;
  const bool isLinear = (scaleMode == SDL_SCALEMODE_LINEAR);
  SDL_GPUSampler*& target = isLinear ? linear_sampler_ : nearest_sampler_;
  if (target != nullptr) return target;

  SDL_GPUSamplerCreateInfo info{};
  info.min_filter = isLinear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  info.mag_filter = isLinear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  info.mipmap_mode = isLinear ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
  info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  target = SDL_CreateGPUSampler(gpu_device_, &info);
  return target;
}

bool MaterialRegistry::CollectExtraSamplerBindings(
    const MaterialSlot& slot, std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers>& bindings) {
  for (std::uint32_t i = 0; i < slot.extraSamplerCount; ++i) {
    const auto& spec = slot.extraSamplers[i];
    if (!spec.active || assets_ == nullptr) return false;
    SDL_Texture* sdlTex = assets_->GetTexture(spec.textureAssetId);
    if (sdlTex == nullptr) {
      Logger::Warn("MaterialRegistry: missing extra sampler texture '" + spec.textureAssetId + "'");
      return false;
    }
    auto* gpuTex = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(sdlTex), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    SDL_GPUSampler* sampler = GetOrCreateSampler(spec.scaleMode);
    if (gpuTex == nullptr || sampler == nullptr) return false;
    bindings[i].texture = gpuTex;
    bindings[i].sampler = sampler;
  }
  return true;
}

bool MaterialRegistry::RebuildMaterialGpuState(SDL_Renderer* renderer, MaterialSlot& slot) {
  ReleaseMaterialGpuState(slot);
  if (gpu_device_ == nullptr || renderer == nullptr) return false;
  if (slot.shaderHandle == 0 || slot.shaderHandle > shaders_.size()) return false;
  const ShaderEntry& sh = shaders_[slot.shaderHandle - 1];
  if (sh.gpuShader == nullptr) return false;

  std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers> bindings{};
  if (!CollectExtraSamplerBindings(slot, bindings)) return false;

  SDL_GPURenderStateCreateInfo stateInfo{};
  stateInfo.fragment_shader = sh.gpuShader;
  stateInfo.num_sampler_bindings = static_cast<Sint32>(slot.extraSamplerCount);
  stateInfo.sampler_bindings = (slot.extraSamplerCount > 0U) ? bindings.data() : nullptr;

  slot.gpuRenderState = SDL_CreateGPURenderState(renderer, &stateInfo);
  if (slot.gpuRenderState == nullptr) {
    Logger::Error("MaterialRegistry::RebuildMaterialGpuState: SDL_CreateGPURenderState failed: " +
                  std::string(SDL_GetError()));
    return false;
  }

  slot.boundTextureGen = (assets_ != nullptr) ? assets_->TextureGeneration() : 0U;
  slot.stateDirty = false;
  slot.uniformDirty = (slot.uniformSize > 0U);
  return true;
}

void MaterialRegistry::BindMaterial(SDL_Renderer* renderer, const MaterialId id) {
  if (gpu_device_ == nullptr || renderer == nullptr) {
    active_material_id_ = id;
    return;
  }

  if (id == kDefaultMaterialId || !IsValidMaterial(id)) {
    ResetMaterial(renderer);
    return;
  }

  MaterialSlot& slot = materials_[id];
  const std::uint64_t currentTexGen = (assets_ != nullptr) ? assets_->TextureGeneration() : 0U;
  const bool texGenChanged = (slot.extraSamplerCount > 0U) && (slot.boundTextureGen != currentTexGen);

  if (slot.stateDirty || texGenChanged) {
    if (!RebuildMaterialGpuState(renderer, slot)) {
      // Latch failure until SetMaterialTexture() or a texture reload bumps TextureGeneration().
      slot.stateDirty = false;
      slot.boundTextureGen = currentTexGen;
      ResetMaterial(renderer);
      return;
    }
    active_material_id_ = kDefaultMaterialId;
  }

  if (slot.gpuRenderState == nullptr) {
    ResetMaterial(renderer);
    return;
  }

  if (slot.uniformDirty && slot.uniformSize > 0U) {
    SDL_SetGPURenderStateFragmentUniforms(slot.gpuRenderState, 0U, slot.uniformData.data(), slot.uniformSize);
    slot.uniformDirty = false;
  }

  if (active_material_id_ != id) {
    SDL_SetGPURenderState(renderer, slot.gpuRenderState);
    active_material_id_ = id;
  }
}

void MaterialRegistry::ResetMaterial(SDL_Renderer* renderer) noexcept {
  if (gpu_device_ != nullptr && renderer != nullptr && active_material_id_ != kDefaultMaterialId) {
    SDL_SetGPURenderState(renderer, nullptr);
  }
  active_material_id_ = kDefaultMaterialId;
}
