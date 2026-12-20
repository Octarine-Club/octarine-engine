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
#ifdef SDL_GPU_SHADERFORMAT_WGSL
  if (path.ends_with(".wgsl")) return SDL_GPU_SHADERFORMAT_WGSL;
#endif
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

std::string StripShaderSuffix(const std::string& rawPath) {
  std::string stem = rawPath;
  for (const char* suffix : {".shader.json", ".frag.msl", ".frag.metallib", ".frag.spv", ".frag.dxil", ".frag.wgsl",
                             ".frag.glsl", ".msl", ".metallib", ".spv", ".dxil", ".wgsl", ".glsl", ".slang", ".hlsl"}) {
    const std::string_view sv(suffix);
    if (stem.size() > sv.size() && stem.ends_with(sv)) {
      stem.resize(stem.size() - sv.size());
      break;
    }
  }
  return stem;
}

std::string_view FormatKeyFromSdl(const SDL_GPUShaderFormat fmt) noexcept {
  if (fmt == SDL_GPU_SHADERFORMAT_MSL) return "msl";
  if (fmt == SDL_GPU_SHADERFORMAT_METALLIB) return "metallib";
  if (fmt == SDL_GPU_SHADERFORMAT_SPIRV) return "spv";
  if (fmt == SDL_GPU_SHADERFORMAT_DXIL) return "dxil";
#ifdef SDL_GPU_SHADERFORMAT_WGSL
  if (fmt == SDL_GPU_SHADERFORMAT_WGSL) return "wgsl";
#endif
  return "";
}

std::optional<ShaderReflection> TryLoadReflectionSidecar(const std::string& rawPath, const AssetManager* assets,
                                                         std::string& outMetaPath) {
  const std::string metaCandidate = StripShaderSuffix(rawPath) + ".shader.json";
  std::string resolved{};
  const auto bytes = ReadShaderBytesIfPresent(metaCandidate, assets, resolved);
  if (!bytes.has_value() || bytes->empty()) return std::nullopt;
  ShaderReflection refl{};
  std::string err{};
  if (!ParseShaderReflectionJson(*bytes, refl, &err)) {
    Logger::Warn("MaterialRegistry: failed to parse reflection sidecar '" + resolved + "': " + err);
    return std::nullopt;
  }
  outMetaPath = std::move(resolved);
  return refl;
}

std::vector<std::pair<std::string, SDL_GPUShaderFormat>> BuildCandidateList(
    const std::string& rawPath, const SDL_GPUShaderFormat supportedFormats) {
  std::vector<std::pair<std::string, SDL_GPUShaderFormat>> list;
  const SDL_GPUShaderFormat explicitFmt = DetectShaderFormatByPath(rawPath);
  if (explicitFmt != SDL_GPU_SHADERFORMAT_INVALID &&
      (supportedFormats == SDL_GPU_SHADERFORMAT_INVALID || (supportedFormats & explicitFmt) != 0U)) {
    list.emplace_back(rawPath, explicitFmt);
  }

  const std::string stem = StripShaderSuffix(rawPath);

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
#ifdef SDL_GPU_SHADERFORMAT_WGSL
  addIfSupported(SDL_GPU_SHADERFORMAT_WGSL, ".frag.wgsl", ".wgsl");
#endif
  return list;
}

const char* ResolveEntrypoint(const ShaderLoadOptions& opts, const ShaderReflection* reflection,
                              const SDL_GPUShaderFormat format) noexcept {
  if (!opts.entrypoint.empty()) {
    return opts.entrypoint.c_str();
  }
  if (reflection != nullptr) {
    if (const auto* b = reflection->FindBackend(FormatKeyFromSdl(format)); b != nullptr && !b->entrypoint.empty()) {
      return b->entrypoint.c_str();
    }
  }
  if (format == SDL_GPU_SHADERFORMAT_MSL || format == SDL_GPU_SHADERFORMAT_METALLIB) {
    return "main0";
  }
  return "main";
}

bool AnyShaderCandidateExists(const std::string& path, const AssetManager* assets) {
  const auto candidates = BuildCandidateList(path, SDL_GPU_SHADERFORMAT_INVALID);
  return std::ranges::any_of(candidates, [&](const auto& cand) {
    return ProbeShaderFileExists(cand.first, assets) || ProbeShaderFileExists(cand.first, nullptr);
  });
}

void ProbeFallbackShaderFiles(const std::string& shaderId, std::string& effectivePath, const bool allowBareFallback,
                              const AssetManager* assets) {
  if (assets == nullptr || assets->GetBasePath().empty()) return;
  if (AnyShaderCandidateExists(effectivePath, assets)) return;
  if (allowBareFallback && AnyShaderCandidateExists(shaderId, assets)) {
    Logger::Warn("MaterialRegistry::LoadShader: resolved bare shader id '" + shaderId +
                 "' from project root; move under 'shaders/' or pass an explicit path.");
    effectivePath = shaderId;
    return;
  }
  Logger::Warn("MaterialRegistry::LoadShader (fallback): no shader artifact found for '" + effectivePath +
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

void RemapUniformBufferFields(std::array<std::uint8_t, MaterialRegistry::kMaxUniformBytes>& uniformData,
                              std::uint32_t& uniformSize, const ShaderReflection& oldRefl,
                              const ShaderReflection& newRefl) noexcept {
  alignas(16) std::array<std::uint8_t, MaterialRegistry::kMaxUniformBytes> nextBuf{};
  for (const auto& newField : newRefl.fields) {
    const auto* oldField = oldRefl.FindField(newField.name);
    if (oldField == nullptr || oldField->type != newField.type || oldField->size != newField.size) continue;
    const bool fitsOld = oldField->offset + oldField->size <= MaterialRegistry::kMaxUniformBytes;
    const bool fitsNew = newField.offset + newField.size <= MaterialRegistry::kMaxUniformBytes;
    if (fitsOld && fitsNew) {
      std::memcpy(nextBuf.data() + newField.offset, uniformData.data() + oldField->offset, newField.size);
    }
  }
  uniformData = nextBuf;
  uniformSize = std::min(newRefl.uniformBlockSize, static_cast<std::uint32_t>(MaterialRegistry::kMaxUniformBytes));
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
    warned_params_ = std::move(other.warned_params_);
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
  warned_params_.clear();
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
                                                                     std::optional<ShaderReflection> reflection,
                                                                     std::string metaPath, std::string binaryPath,
                                                                     SDL_GPUShader* gpuShader) {
  ShaderEntry entry{};
  entry.id = shaderId;
  entry.effectiveSamplers = std::max(1U, effectiveOpts.numSamplers.value_or(reflection ? reflection->numSamplers : 1U));
  entry.effectiveUniformBuffers =
      effectiveOpts.numUniformBuffers.value_or(reflection ? reflection->numUniformBuffers : 1U);
  entry.options = std::move(effectiveOpts);
  entry.reflection = std::move(reflection);
  entry.resolvedMetaPath = std::move(metaPath);
  entry.resolvedBinaryPath = std::move(binaryPath);
  entry.gpuShader = gpuShader;
  entry.generation = 1;
  entry.valid = true;
  shaders_.push_back(std::move(entry));
  const auto handle = static_cast<ShaderHandle>(shaders_.size());
  shader_by_id_.emplace(shaderId, handle);
  return handle;
}

SDL_GPUShader* MaterialRegistry::CreateGpuShaderFromCandidates(
    const std::string& shaderId, const ShaderLoadOptions& effectiveOpts, const ShaderReflection* reflection,
    const std::uint32_t numSamplers, const std::uint32_t numUniformBuffers, std::string& outResolvedPath) const {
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
  createInfo.entrypoint = ResolveEntrypoint(effectiveOpts, reflection, resolved->format);
  createInfo.format = resolved->format;
  createInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
  createInfo.num_samplers = numSamplers;
  createInfo.num_storage_textures = (reflection != nullptr) ? reflection->numStorageTextures : 0U;
  createInfo.num_storage_buffers = (reflection != nullptr) ? reflection->numStorageBuffers : 0U;
  createInfo.num_uniform_buffers = numUniformBuffers;

  SDL_GPUShader* gpuShader = SDL_CreateGPUShader(gpu_device_, &createInfo);
  if (gpuShader == nullptr) {
    Logger::Error("MaterialRegistry::LoadShader: SDL_CreateGPUShader failed for '" + shaderId + "' (" +
                  resolved->resolvedPath + "): " + std::string(SDL_GetError()));
  } else {
    outResolvedPath = resolved->resolvedPath;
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
  const bool defaultedPath = effectiveOpts.path.empty();
  const bool allowBareFallback =
      defaultedPath && (shaderId.find('/') == std::string::npos) && (shaderId.find('\\') == std::string::npos);
  if (defaultedPath) {
    effectiveOpts.path = "shaders/" + shaderId;
  }

  if (gpu_device_ == nullptr) {
    // Headless or non-GPU fallback mode: validate existence when assets_ is wired,
    // or accept as a stub handle for pure unit tests.
    ProbeFallbackShaderFiles(shaderId, effectiveOpts.path, allowBareFallback, assets_);
    std::string metaPath{};
    auto reflection = TryLoadReflectionSidecar(effectiveOpts.path, assets_, metaPath);
    return RegisterShaderEntry(shaderId, std::move(effectiveOpts), std::move(reflection), std::move(metaPath), {},
                               nullptr);
  }

  if (allowBareFallback && !AnyShaderCandidateExists(effectiveOpts.path, assets_) &&
      AnyShaderCandidateExists(shaderId, assets_)) {
    Logger::Warn("MaterialRegistry::LoadShader: resolved bare shader id '" + shaderId +
                 "' from project root; move under 'shaders/' or pass an explicit path.");
    effectiveOpts.path = shaderId;
  }

  std::string metaPath{};
  auto reflection = TryLoadReflectionSidecar(effectiveOpts.path, assets_, metaPath);
  const std::uint32_t numSamplers =
      std::max(1U, effectiveOpts.numSamplers.value_or(reflection ? reflection->numSamplers : 1U));
  const std::uint32_t numUniformBuffers =
      effectiveOpts.numUniformBuffers.value_or(reflection ? reflection->numUniformBuffers : 1U);

  std::string binaryPath{};
  SDL_GPUShader* gpuShader = CreateGpuShaderFromCandidates(shaderId, effectiveOpts, reflection ? &*reflection : nullptr,
                                                           numSamplers, numUniformBuffers, binaryPath);
  if (gpuShader == nullptr) {
    return 0;
  }
  return RegisterShaderEntry(shaderId, std::move(effectiveOpts), std::move(reflection), std::move(metaPath),
                             std::move(binaryPath), gpuShader);
}

MaterialRegistry::ShaderHandle MaterialRegistry::FindShader(const std::string& shaderId) const noexcept {
  const auto it = shader_by_id_.find(shaderId);
  return (it != shader_by_id_.end()) ? it->second : 0;
}

const ShaderReflection* MaterialRegistry::GetShaderReflection(const ShaderHandle shader) const noexcept {
  if (shader == 0 || shader > shaders_.size() || !shaders_[shader - 1].valid) return nullptr;
  const auto& refl = shaders_[shader - 1].reflection;
  return refl.has_value() ? &*refl : nullptr;
}

const ShaderReflection* MaterialRegistry::GetMaterialReflection(const MaterialId id) const noexcept {
  return IsValidMaterial(id) ? GetShaderReflection(materials_[id].shaderHandle) : nullptr;
}

std::optional<MaterialRegistry::ShaderWatchInfo> MaterialRegistry::GetShaderWatchInfo(const ShaderHandle shader) const {
  if (shader == 0 || shader > shaders_.size() || !shaders_[shader - 1].valid) return std::nullopt;
  const auto& entry = shaders_[shader - 1];
  ShaderWatchInfo info{};
  info.id = entry.id;
  info.stemPath = StripShaderSuffix(entry.options.path);
  info.sourcePath = entry.reflection.has_value() ? entry.reflection->sourcePath : std::string{};
  info.metaPath = entry.resolvedMetaPath;
  info.binaryPath = entry.resolvedBinaryPath;
  return info;
}

void MaterialRegistry::PreserveUniformsAcrossReload(const ShaderHandle handle,
                                                    const std::optional<ShaderReflection>& oldRefl,
                                                    const std::optional<ShaderReflection>& newRefl) noexcept {
  for (std::size_t idx = 1; idx < kMaxMaterials; ++idx) {
    MaterialSlot& slot = materials_[idx];
    if (!slot.inUse || slot.shaderHandle != handle) continue;
    if (oldRefl.has_value() && newRefl.has_value()) {
      RemapUniformBufferFields(slot.uniformData, slot.uniformSize, *oldRefl, *newRefl);
    } else if (newRefl.has_value() && newRefl->uniformBlockSize > 0U) {
      slot.uniformSize = std::min(newRefl->uniformBlockSize, static_cast<std::uint32_t>(kMaxUniformBytes));
    }
    slot.stateDirty = true;
    slot.uniformDirty = (slot.uniformSize > 0U);
  }
}

void MaterialRegistry::SwapReloadedGpuShader(const ShaderHandle shader, ShaderEntry& entry,
                                             SDL_GPUShader* newGpuShader) noexcept {
  // Unbind any active material using the old shader and destroy its SDL_GPURenderState
  // before releasing the SDL_GPUShader handle.
  for (std::size_t idx = 1; idx < kMaxMaterials; ++idx) {
    if (!materials_[idx].inUse || materials_[idx].shaderHandle != shader) continue;
    if (active_material_id_ == idx && renderer_ != nullptr) {
      ResetMaterial(renderer_);
    }
    ReleaseMaterialGpuState(materials_[idx]);
  }
  if (entry.gpuShader != nullptr) {
    SDL_ReleaseGPUShader(gpu_device_, entry.gpuShader);
  }
  entry.gpuShader = newGpuShader;
}

bool MaterialRegistry::ReloadShader(const std::string& shaderId) { return ReloadShader(FindShader(shaderId)); }

bool MaterialRegistry::ReloadShader(const ShaderHandle shader) {
  if (shader == 0 || shader > shaders_.size() || !shaders_[shader - 1].valid) return false;
  ShaderEntry& entry = shaders_[shader - 1];

  std::string newMetaPath{};
  auto newReflection = TryLoadReflectionSidecar(entry.options.path, assets_, newMetaPath);
  const std::uint32_t numSamplers =
      std::max(1U, entry.options.numSamplers.value_or(newReflection ? newReflection->numSamplers : 1U));
  const std::uint32_t numUniformBuffers =
      entry.options.numUniformBuffers.value_or(newReflection ? newReflection->numUniformBuffers : 1U);

  std::string newBinaryPath = entry.resolvedBinaryPath;
  if (gpu_device_ != nullptr) {
    SDL_GPUShader* newGpuShader =
        CreateGpuShaderFromCandidates(entry.id, entry.options, newReflection ? &*newReflection : nullptr, numSamplers,
                                      numUniformBuffers, newBinaryPath);
    if (newGpuShader == nullptr) {
      Logger::Warn("MaterialRegistry::ReloadShader: keeping previous shader for '" + entry.id +
                   "' after reload error.");
      return false;
    }
    SwapReloadedGpuShader(shader, entry, newGpuShader);
  }

  const std::string warnPrefix = entry.id + ":";
  std::erase_if(warned_params_, [&](const std::string& key) { return key.starts_with(warnPrefix); });

  const auto oldReflection = std::move(entry.reflection);
  entry.reflection = std::move(newReflection);
  entry.resolvedMetaPath = std::move(newMetaPath);
  entry.resolvedBinaryPath = std::move(newBinaryPath);
  entry.effectiveSamplers = numSamplers;
  entry.effectiveUniformBuffers = numUniformBuffers;
  ++entry.generation;

  PreserveUniformsAcrossReload(shader, oldReflection, entry.reflection);
  Logger::Info("MaterialRegistry::ReloadShader: reloaded '" + entry.id + "' (gen " + std::to_string(entry.generation) +
               ").");
  return true;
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
      const auto& sh = shaders_[shader - 1];
      if (sh.reflection.has_value() && sh.reflection->uniformBlockSize > 0U) {
        slot.uniformSize = std::min(sh.reflection->uniformBlockSize, static_cast<std::uint32_t>(kMaxUniformBytes));
        slot.uniformDirty = true;
      } else {
        slot.uniformDirty = false;
      }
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
  if (world_post_material_id_ == id) {
    world_post_material_id_ = kDefaultMaterialId;
  }
  if (bloom_config_.extractMat == id || bloom_config_.blurHMat == id || bloom_config_.blurVMat == id ||
      bloom_config_.compositeMat == id) {
    bloom_config_ = BloomConfig{};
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
  world_post_material_id_ = kDefaultMaterialId;
  world_post_max_layer_ = 97U;
  bloom_config_ = BloomConfig{};
}

namespace {
void RefreshSlotExtraSamplerCount(auto& slot) noexcept {
  std::uint32_t maxCount = 0;
  bool hasAsset = false;
  for (std::uint32_t i = 0; i < MaterialRegistry::kMaxExtraSamplers; ++i) {
    if (slot.extraSamplers[i].active) {
      maxCount = i + 1U;
      if (slot.extraSamplers[i].rawTexture == nullptr) {
        hasAsset = true;
      }
    }
  }
  slot.extraSamplerCount = maxCount;
  slot.hasAssetSampler = hasAsset;
}
}  // namespace

void MaterialRegistry::ClearRawTextureSlotIfSet(const MaterialId id, const std::uint32_t extraSlotIndex) noexcept {
  if (!IsValidMaterial(id) || extraSlotIndex >= kMaxExtraSamplers) return;
  MaterialSlot& slot = materials_[id];
  if (slot.extraSamplers[extraSlotIndex].rawTexture == nullptr) return;
  if (active_material_id_ == id && renderer_ != nullptr) {
    ResetMaterial(renderer_);
  }
  slot.extraSamplers[extraSlotIndex] = ExtraSamplerBindingSpec{};
  RefreshSlotExtraSamplerCount(slot);
  ReleaseMaterialGpuState(slot);
}

void MaterialRegistry::SetBloomConfig(const BloomConfig& cfg) noexcept {
  const MaterialId prevComp = bloom_config_.compositeMat;
  bloom_config_ = cfg;
  if (prevComp != kDefaultMaterialId && (prevComp != cfg.compositeMat || !cfg.enabled)) {
    ClearRawTextureSlotIfSet(prevComp, 0U);
  }
}

void MaterialRegistry::SetBloomEnabled(const bool enabled) noexcept {
  bloom_config_.enabled = enabled;
  if (!enabled && bloom_config_.compositeMat != kDefaultMaterialId) {
    ClearRawTextureSlotIfSet(bloom_config_.compositeMat, 0U);
  }
}

bool MaterialRegistry::SetMaterialTexture(const MaterialId id, const std::uint32_t extraSlotIndex,
                                          const std::string& textureAssetId, const SDL_ScaleMode scaleMode) {
  if (!IsValidMaterial(id) || extraSlotIndex >= kMaxExtraSamplers) {
    return false;
  }
  MaterialSlot& slot = materials_[id];
  ExtraSamplerBindingSpec& spec = slot.extraSamplers[extraSlotIndex];
  spec.textureAssetId = textureAssetId;
  spec.rawTexture = nullptr;
  spec.scaleMode = scaleMode;
  spec.active = !textureAssetId.empty();

  RefreshSlotExtraSamplerCount(slot);
  slot.stateDirty = true;
  return true;
}

bool MaterialRegistry::SetMaterialRawTexture(const MaterialId id, const std::uint32_t extraSlotIndex,
                                             SDL_Texture* const rawTexture, const SDL_ScaleMode scaleMode) noexcept {
  if (!IsValidMaterial(id) || extraSlotIndex >= kMaxExtraSamplers) {
    return false;
  }
  MaterialSlot& slot = materials_[id];
  ExtraSamplerBindingSpec& spec = slot.extraSamplers[extraSlotIndex];
  const bool nextActive = (rawTexture != nullptr);
  if (spec.textureAssetId.empty() && spec.rawTexture == rawTexture && spec.scaleMode == scaleMode &&
      spec.active == nextActive) {
    return true;
  }
  spec.textureAssetId.clear();
  spec.rawTexture = rawTexture;
  spec.scaleMode = scaleMode;
  spec.active = nextActive;

  RefreshSlotExtraSamplerCount(slot);
  slot.stateDirty = true;
  return true;
}

bool MaterialRegistry::ClearMaterialTexture(const MaterialId id, const std::uint32_t extraSlotIndex) noexcept {
  if (!IsValidMaterial(id) || extraSlotIndex >= kMaxExtraSamplers) {
    return false;
  }
  MaterialSlot& slot = materials_[id];
  ExtraSamplerBindingSpec& spec = slot.extraSamplers[extraSlotIndex];
  if (!spec.active && spec.rawTexture == nullptr && spec.textureAssetId.empty()) {
    return true;
  }
  spec = ExtraSamplerBindingSpec{};
  RefreshSlotExtraSamplerCount(slot);
  slot.stateDirty = true;
  return true;
}

void MaterialRegistry::InvalidateRawTexture(SDL_Texture* const rawTexture) noexcept {
  if (rawTexture == nullptr) return;
  for (std::size_t idx = 1; idx < kMaxMaterials; ++idx) {
    MaterialSlot& slot = materials_[idx];
    if (!slot.inUse) continue;
    bool cleared = false;
    for (auto& spec : slot.extraSamplers) {
      if (spec.rawTexture == rawTexture) {
        spec = ExtraSamplerBindingSpec{};
        cleared = true;
      }
    }
    if (cleared) {
      if (active_material_id_ == idx && renderer_ != nullptr) {
        ResetMaterial(renderer_);
      }
      RefreshSlotExtraSamplerCount(slot);
      ReleaseMaterialGpuState(slot);
    }
  }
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

void MaterialRegistry::WarnParamOnce(const std::string& shaderId, const std::string_view name,
                                     const std::string& detail) const noexcept {
  try {
    std::string key;
    key.reserve(shaderId.size() + 1 + name.size());
    key.append(shaderId);
    key.push_back(':');
    key.append(name);
    if (warned_params_.insert(std::move(key)).second) {
      Logger::Warn("MaterialRegistry::SetParam ('" + shaderId + "." + std::string(name) + "'): " + detail);
    }
  } catch (...) {
    // Keep WriteReflectedParam / SetParam* strictly noexcept even under allocation failure.
  }
}

bool MaterialRegistry::WriteReflectedParam(const MaterialId id, const std::string_view name,
                                           const ShaderUniformType expectedType, const void* data,
                                           const std::uint32_t size) noexcept {
  if (!IsValidMaterial(id) || data == nullptr || size == 0U) return false;
  const ShaderEntry& sh = shaders_[materials_[id].shaderHandle - 1];
  if (!sh.reflection.has_value()) {
    WarnParamOnce(sh.id, name, "shader has no loaded .shader.json reflection metadata.");
    return false;
  }
  const ShaderUniformField* field = sh.reflection->FindField(name);
  if (field == nullptr) {
    WarnParamOnce(sh.id, name, "unknown uniform parameter.");
    return false;
  }
  if (field->type != expectedType || field->size != size) {
    WarnParamOnce(sh.id, name,
                  std::string("type mismatch: shader declares '") + ShaderUniformTypeName(field->type) +
                      "', caller passed '" + ShaderUniformTypeName(expectedType) + "'.");
    return false;
  }
  return SetUniformBytes(id, field->offset, data, size);
}

bool MaterialRegistry::SetParamFloat(const MaterialId id, const std::string_view name, const float v0) noexcept {
  return WriteReflectedParam(id, name, ShaderUniformType::Float, &v0, sizeof(v0));
}

bool MaterialRegistry::SetParamVec2(const MaterialId id, const std::string_view name, const float x,
                                    const float y) noexcept {
  const float vals[2] = {x, y};
  return WriteReflectedParam(id, name, ShaderUniformType::Vec2, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamVec4(const MaterialId id, const std::string_view name, const float x, const float y,
                                    const float z, const float w) noexcept {
  const float vals[4] = {x, y, z, w};
  return WriteReflectedParam(id, name, ShaderUniformType::Vec4, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamInt(const MaterialId id, const std::string_view name, const std::int32_t v0) noexcept {
  return WriteReflectedParam(id, name, ShaderUniformType::Int, &v0, sizeof(v0));
}

bool MaterialRegistry::SetParamIVec2(const MaterialId id, const std::string_view name, const std::int32_t x,
                                     const std::int32_t y) noexcept {
  const std::int32_t vals[2] = {x, y};
  return WriteReflectedParam(id, name, ShaderUniformType::IVec2, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamIVec4(const MaterialId id, const std::string_view name, const std::int32_t x,
                                     const std::int32_t y, const std::int32_t z, const std::int32_t w) noexcept {
  const std::int32_t vals[4] = {x, y, z, w};
  return WriteReflectedParam(id, name, ShaderUniformType::IVec4, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamUint(const MaterialId id, const std::string_view name, const std::uint32_t v0) noexcept {
  return WriteReflectedParam(id, name, ShaderUniformType::Uint, &v0, sizeof(v0));
}

bool MaterialRegistry::SetParamUVec2(const MaterialId id, const std::string_view name, const std::uint32_t x,
                                     const std::uint32_t y) noexcept {
  const std::uint32_t vals[2] = {x, y};
  return WriteReflectedParam(id, name, ShaderUniformType::UVec2, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamUVec4(const MaterialId id, const std::string_view name, const std::uint32_t x,
                                     const std::uint32_t y, const std::uint32_t z, const std::uint32_t w) noexcept {
  const std::uint32_t vals[4] = {x, y, z, w};
  return WriteReflectedParam(id, name, ShaderUniformType::UVec4, vals, sizeof(vals));
}

bool MaterialRegistry::SetParamMat4(const MaterialId id, const std::string_view name, const float* m16) noexcept {
  return WriteReflectedParam(id, name, ShaderUniformType::Mat4, m16, sizeof(float) * 16U);
}

bool MaterialRegistry::SetParamTexture(const MaterialId id, const std::string_view name,
                                       const std::string& textureAssetId, const SDL_ScaleMode scaleMode) {
  if (!IsValidMaterial(id)) return false;
  const ShaderEntry& sh = shaders_[materials_[id].shaderHandle - 1];
  if (!sh.reflection.has_value()) {
    WarnParamOnce(sh.id, name, "shader has no loaded .shader.json reflection metadata.");
    return false;
  }
  const ShaderSamplerDesc* desc = sh.reflection->FindExtraSampler(name);
  if (desc == nullptr) {
    WarnParamOnce(sh.id, name, "unknown extra sampler parameter.");
    return false;
  }
  return SetMaterialTexture(id, desc->extraSlot, textureAssetId, scaleMode);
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

namespace {

SDL_Texture* ResolveExtraSamplerSdlTexture(AssetManager* assets, SDL_Texture* rawTexture,
                                           const std::string& textureAssetId) {
  if (rawTexture != nullptr) return rawTexture;
  if (assets == nullptr) {
    Logger::Warn("MaterialRegistry: cannot bind asset sampler texture(s) without an AssetManager.");
    return nullptr;
  }
  SDL_Texture* sdlTex = assets->GetTexture(textureAssetId);
  if (sdlTex == nullptr) {
    Logger::Warn("MaterialRegistry: missing extra sampler texture '" + textureAssetId + "'");
  }
  return sdlTex;
}

}  // namespace

bool MaterialRegistry::CollectExtraSamplerBindings(
    const MaterialSlot& slot, std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers>& bindings) {
  for (std::uint32_t i = 0; i < slot.extraSamplerCount; ++i) {
    const auto& spec = slot.extraSamplers[i];
    if (!spec.active) {
      Logger::Warn("MaterialRegistry: extra sampler slot " + std::to_string(i) +
                   " is unbound (bindings must be contiguous from 0.." + std::to_string(slot.extraSamplerCount - 1U) +
                   ").");
      return false;
    }
    SDL_Texture* sdlTex = ResolveExtraSamplerSdlTexture(assets_, spec.rawTexture, spec.textureAssetId);
    if (sdlTex == nullptr) return false;
    auto* gpuTex = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(sdlTex), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    SDL_GPUSampler* sampler = GetOrCreateSampler(spec.scaleMode);
    if (gpuTex == nullptr || sampler == nullptr) {
      const std::string label = spec.textureAssetId.empty() ? std::string("<raw>") : spec.textureAssetId;
      Logger::Warn("MaterialRegistry: failed to resolve GPU texture/sampler for '" + label + "'");
      return false;
    }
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

  const std::uint32_t expectedExtraSamplers = (sh.effectiveSamplers > 0U) ? (sh.effectiveSamplers - 1U) : 0U;
  if (slot.extraSamplerCount != expectedExtraSamplers) {
    Logger::Error("MaterialRegistry::RebuildMaterialGpuState: shader '" + sh.id + "' declares " +
                  std::to_string(sh.effectiveSamplers) + " total sampler(s) (requires " +
                  std::to_string(expectedExtraSamplers) + " extra binding(s)), but material has " +
                  std::to_string(slot.extraSamplerCount) + " bound.");
    return false;
  }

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
  const bool texGenChanged = slot.hasAssetSampler && (slot.boundTextureGen != currentTexGen);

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
