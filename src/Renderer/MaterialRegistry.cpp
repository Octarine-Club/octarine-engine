#include "Renderer/MaterialRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SdlFileReader.h"
#include "General/Logger.h"

namespace {

struct ResolvedShaderBytes {
  std::string bytes{};
  std::string resolvedPath{};
  MaterialShaderFormat format = MaterialShaderFormat::Invalid;
};

MaterialScaleMode ToMaterialScaleMode(const SDL_ScaleMode mode) noexcept {
  return (mode == SDL_SCALEMODE_LINEAR) ? MaterialScaleMode::Linear : MaterialScaleMode::Nearest;
}

SDL_ScaleMode ToSdlScaleMode(const MaterialScaleMode mode) noexcept {
  return (mode == MaterialScaleMode::Linear) ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST;
}

MaterialShaderFormat ToMaterialShaderFormatMask(const SDL_GPUShaderFormat sdlMask) noexcept {
  MaterialShaderFormat out = MaterialShaderFormat::Invalid;
  if ((sdlMask & SDL_GPU_SHADERFORMAT_MSL) != 0U) out = out | MaterialShaderFormat::Msl;
  if ((sdlMask & SDL_GPU_SHADERFORMAT_METALLIB) != 0U) out = out | MaterialShaderFormat::Metallib;
  if ((sdlMask & SDL_GPU_SHADERFORMAT_SPIRV) != 0U) out = out | MaterialShaderFormat::Spirv;
  if ((sdlMask & SDL_GPU_SHADERFORMAT_DXIL) != 0U) out = out | MaterialShaderFormat::Dxil;
#ifdef SDL_GPU_SHADERFORMAT_WGSL
  if ((sdlMask & SDL_GPU_SHADERFORMAT_WGSL) != 0U) out = out | MaterialShaderFormat::Wgsl;
#endif
  return out;
}

SDL_GPUShaderFormat ToSdlShaderFormat(const MaterialShaderFormat format) noexcept {
  switch (format) {
    case MaterialShaderFormat::Msl:
      return SDL_GPU_SHADERFORMAT_MSL;
    case MaterialShaderFormat::Metallib:
      return SDL_GPU_SHADERFORMAT_METALLIB;
    case MaterialShaderFormat::Spirv:
      return SDL_GPU_SHADERFORMAT_SPIRV;
    case MaterialShaderFormat::Dxil:
      return SDL_GPU_SHADERFORMAT_DXIL;
    case MaterialShaderFormat::Wgsl:
#ifdef SDL_GPU_SHADERFORMAT_WGSL
      return SDL_GPU_SHADERFORMAT_WGSL;
#else
      return SDL_GPU_SHADERFORMAT_INVALID;
#endif
    case MaterialShaderFormat::Invalid:
      break;
  }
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

std::optional<ShaderReflection> TryLoadReflectionSidecar(const std::string& rawPath, const AssetManager* assets,
                                                         std::string& outMetaPath,
                                                         bool* outHadInvalidSidecar = nullptr) {
  if (outHadInvalidSidecar != nullptr) *outHadInvalidSidecar = false;
  const std::string metaCandidate = StripShaderSuffix(rawPath) + ".shader.json";
  std::string resolved{};
  const auto bytes = ReadShaderBytesIfPresent(metaCandidate, assets, resolved);
  if (!bytes.has_value()) return std::nullopt;
  if (bytes->empty()) {
    Logger::Warn("MaterialRegistry: reflection sidecar '" + resolved + "' is empty.");
    if (outHadInvalidSidecar != nullptr) *outHadInvalidSidecar = true;
    return std::nullopt;
  }
  ShaderReflection refl{};
  std::string err{};
  if (!ParseShaderReflectionJson(*bytes, refl, &err)) {
    Logger::Warn("MaterialRegistry: failed to parse reflection sidecar '" + resolved + "': " + err);
    if (outHadInvalidSidecar != nullptr) *outHadInvalidSidecar = true;
    return std::nullopt;
  }
  if (const auto validation = ValidateShaderReflection(refl); !validation.Ok()) {
    Logger::Warn("MaterialRegistry: invalid reflection sidecar '" + resolved + "': " + validation.error);
    if (outHadInvalidSidecar != nullptr) *outHadInvalidSidecar = true;
    return std::nullopt;
  }
  outMetaPath = std::move(resolved);
  return refl;
}

bool AnyShaderCandidateExists(const std::string& path, const AssetManager* assets) {
  const auto candidates = BuildShaderFormatCandidates(path, MaterialShaderFormat::Invalid);
  return std::ranges::any_of(candidates, [&](const ShaderFormatCandidate& cand) {
    return ProbeShaderFileExists(cand.path, assets) || ProbeShaderFileExists(cand.path, nullptr);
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

std::optional<ResolvedShaderBytes> ResolveFirstMatchingShader(const std::vector<ShaderFormatCandidate>& candidates,
                                                              const AssetManager* assets) {
  for (const auto& cand : candidates) {
    std::string fullResolved{};
    if (auto bytes = ReadShaderBytesIfPresent(cand.path, assets, fullResolved); bytes && !bytes->empty()) {
      return ResolvedShaderBytes{std::move(*bytes), std::move(fullResolved), cand.format};
    }
  }
  return std::nullopt;
}

template <typename SlotT>
std::array<MaterialSamplerSlotSpec, MaterialRegistry::kMaxExtraSamplers> ToSamplerPlanSpecs(const SlotT& slot) {
  std::array<MaterialSamplerSlotSpec, MaterialRegistry::kMaxExtraSamplers> specs{};
  for (std::size_t i = 0; i < MaterialRegistry::kMaxExtraSamplers; ++i) {
    const auto& src = slot.extraSamplers[i];
    specs[i].textureAssetId = src.textureAssetId;
    specs[i].scaleMode = ToMaterialScaleMode(src.scaleMode);
    specs[i].hasRawTexture = (src.rawTexture != nullptr);
    specs[i].active = src.active;
  }
  return specs;
}

template <typename SlotT>
void RefreshSlotExtraSamplerCount(SlotT& slot) noexcept {
  std::array<MaterialSamplerSlotSpec, MaterialRegistry::kMaxExtraSamplers> specs{};
  for (std::size_t i = 0; i < MaterialRegistry::kMaxExtraSamplers; ++i) {
    specs[i].hasRawTexture = (slot.extraSamplers[i].rawTexture != nullptr);
    specs[i].active = slot.extraSamplers[i].active;
  }
  const MaterialSamplerSummary summary = SummarizeExtraSamplers(specs);
  slot.extraSamplerCount = summary.extraSamplerCount;
  slot.hasAssetSampler = summary.hasAssetSampler;
}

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

ShaderCreatePlan MakeShaderCreatePlan(const std::string& shaderId, const ShaderLoadOptions& opts,
                                      const ShaderReflection* reflection, const MaterialShaderFormat supportedFormats) {
  ShaderCreatePlanInput input{};
  input.shaderId = shaderId;
  input.requestedPath = opts.path;
  input.numSamplersOverride = opts.numSamplers;
  input.numUniformBuffersOverride = opts.numUniformBuffers;
  input.entrypointOverride = opts.entrypoint;
  input.reflection = reflection;
  input.supportedFormats = supportedFormats;
  return BuildShaderCreatePlan(input);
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
    world_post_material_id_ = std::exchange(other.world_post_material_id_, kDefaultMaterialId);
    world_post_max_layer_ = std::exchange(other.world_post_max_layer_, 97U);
    bloom_config_ = std::exchange(other.bloom_config_, BloomConfig{});
#ifdef OCTARINE_PROFILING
    frame_stats_ = std::exchange(other.frame_stats_, FrameStats{});
#endif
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

ShaderCreatePlan MaterialRegistry::PlanShaderLoad(const std::string& shaderId, const ShaderLoadOptions& opts,
                                                  const MaterialShaderFormat supportedFormats) const {
  return MakeShaderCreatePlan(shaderId, opts, nullptr, supportedFormats);
}

MaterialRegistry::ShaderHandle MaterialRegistry::RegisterShaderEntry(const std::string& shaderId,
                                                                     ShaderLoadOptions effectiveOpts,
                                                                     std::optional<ShaderReflection> reflection,
                                                                     const ShaderCreatePlan& plan, std::string metaPath,
                                                                     std::string binaryPath, SDL_GPUShader* gpuShader) {
  if (shaders_.size() >= static_cast<std::size_t>(std::numeric_limits<ShaderHandle>::max())) {
    if (gpuShader != nullptr && gpu_device_ != nullptr) {
      SDL_ReleaseGPUShader(gpu_device_, gpuShader);
    }
    Logger::Error("MaterialRegistry::LoadShader: shader registry capacity (65535) exhausted.");
    return 0;
  }
  ShaderEntry entry{};
  entry.id = shaderId;
  entry.effectiveSamplers = plan.numSamplers;
  entry.effectiveUniformBuffers = plan.numUniformBuffers;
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

SDL_GPUShader* MaterialRegistry::CreateGpuShaderFromPlan(const std::string& shaderId,
                                                         const ShaderLoadOptions& effectiveOpts,
                                                         const ShaderReflection* reflection,
                                                         const ShaderCreatePlan& plan,
                                                         std::string& outResolvedPath) const {
  if (!plan.Ok()) {
    Logger::Error("MaterialRegistry::LoadShader: invalid shader plan for '" + shaderId + "': " + plan.error);
    return nullptr;
  }
  const auto resolved = ResolveFirstMatchingShader(plan.candidates, assets_);
  if (!resolved.has_value()) {
    Logger::Error("MaterialRegistry::LoadShader: failed to load shader binary for '" + shaderId + "' (path '" +
                  effectiveOpts.path + "')");
    return nullptr;
  }

  const ShaderBinaryPlan binPlan =
      BuildShaderBinaryPlan(plan, resolved->bytes.size(), resolved->format, effectiveOpts.entrypoint, reflection);
  const SDL_GPUShaderFormat sdlFormat = ToSdlShaderFormat(binPlan.format);
  if (!binPlan.Ok() || sdlFormat == SDL_GPU_SHADERFORMAT_INVALID) {
    Logger::Error("MaterialRegistry::LoadShader: invalid shader binary plan for '" + shaderId + "': " + binPlan.error);
    return nullptr;
  }

  SDL_GPUShaderCreateInfo createInfo{};
  createInfo.code_size = binPlan.codeSize;
  createInfo.code = reinterpret_cast<const Uint8*>(resolved->bytes.data());
  createInfo.entrypoint = binPlan.entrypoint.c_str();
  createInfo.format = sdlFormat;
  createInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
  createInfo.num_samplers = binPlan.numSamplers;
  createInfo.num_storage_textures = binPlan.numStorageTextures;
  createInfo.num_storage_buffers = binPlan.numStorageBuffers;
  createInfo.num_uniform_buffers = binPlan.numUniformBuffers;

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
  if (const auto existing = FindShader(shaderId); !shaderId.empty() && existing != 0) {
    return existing;
  }

  const ShaderCreatePlan initialPlan = MakeShaderCreatePlan(shaderId, opts, nullptr, MaterialShaderFormat::Invalid);
  if (!initialPlan.Ok()) {
    Logger::Warn("MaterialRegistry::LoadShader: " + initialPlan.error);
    return 0;
  }

  ShaderLoadOptions effectiveOpts = opts;
  effectiveOpts.path = initialPlan.effectivePath;

  if (gpu_device_ == nullptr) {
    ProbeFallbackShaderFiles(shaderId, effectiveOpts.path, initialPlan.allowBareFallback, assets_);
    std::string metaPath{};
    auto reflection = TryLoadReflectionSidecar(effectiveOpts.path, assets_, metaPath);
    const ShaderCreatePlan finalPlan = MakeShaderCreatePlan(
        shaderId, effectiveOpts, reflection ? &*reflection : nullptr, MaterialShaderFormat::Invalid);
    if (!finalPlan.Ok()) {
      Logger::Warn("MaterialRegistry::LoadShader: " + finalPlan.error);
      return 0;
    }
    return RegisterShaderEntry(shaderId, std::move(effectiveOpts), std::move(reflection), finalPlan,
                               std::move(metaPath), {}, nullptr);
  }

  if (initialPlan.allowBareFallback && !AnyShaderCandidateExists(effectiveOpts.path, assets_) &&
      AnyShaderCandidateExists(shaderId, assets_)) {
    Logger::Warn("MaterialRegistry::LoadShader: resolved bare shader id '" + shaderId +
                 "' from project root; move under 'shaders/' or pass an explicit path.");
    effectiveOpts.path = shaderId;
  }

  std::string metaPath{};
  auto reflection = TryLoadReflectionSidecar(effectiveOpts.path, assets_, metaPath);
  const MaterialShaderFormat supportedFormats = ToMaterialShaderFormatMask(SDL_GetGPUShaderFormats(gpu_device_));
  const ShaderCreatePlan gpuPlan =
      MakeShaderCreatePlan(shaderId, effectiveOpts, reflection ? &*reflection : nullptr, supportedFormats);
  if (!gpuPlan.Ok()) {
    Logger::Error("MaterialRegistry::LoadShader: " + gpuPlan.error);
    return 0;
  }

  std::string binaryPath{};
  SDL_GPUShader* gpuShader =
      CreateGpuShaderFromPlan(shaderId, effectiveOpts, reflection ? &*reflection : nullptr, gpuPlan, binaryPath);
  if (gpuShader == nullptr) {
    return 0;
  }
  return RegisterShaderEntry(shaderId, std::move(effectiveOpts), std::move(reflection), gpuPlan, std::move(metaPath),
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
      slot.uniforms.RemapAcrossReload(*oldRefl, *newRefl);
    } else if (newRefl.has_value() && newRefl->uniformBlockSize > 0U) {
      slot.uniforms.size =
          RoundUpUniformSize16(std::min(newRefl->uniformBlockSize, static_cast<std::uint32_t>(kMaxUniformBytes)));
      slot.uniforms.dirty = (slot.uniforms.size > 0U);
    } else {
      slot.uniforms.dirty = (slot.uniforms.size > 0U);
    }
    slot.stateDirty = true;
  }
}

void MaterialRegistry::SwapReloadedGpuShader(const ShaderHandle shader, ShaderEntry& entry,
                                             SDL_GPUShader* newGpuShader) noexcept {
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
  bool hadInvalidSidecar = false;
  auto newReflection = TryLoadReflectionSidecar(entry.options.path, assets_, newMetaPath, &hadInvalidSidecar);
  if (hadInvalidSidecar) {
    Logger::Warn("MaterialRegistry::ReloadShader: keeping previous shader for '" + entry.id +
                 "' after malformed reflection sidecar.");
    return false;
  }
  const MaterialShaderFormat supportedFormats = (gpu_device_ != nullptr)
                                                    ? ToMaterialShaderFormatMask(SDL_GetGPUShaderFormats(gpu_device_))
                                                    : MaterialShaderFormat::Invalid;
  const ShaderCreatePlan reloadPlan =
      MakeShaderCreatePlan(entry.id, entry.options, newReflection ? &*newReflection : nullptr, supportedFormats);
  if (!reloadPlan.Ok()) {
    Logger::Warn("MaterialRegistry::ReloadShader: keeping previous shader for '" + entry.id +
                 "' after invalid reload plan: " + reloadPlan.error);
    return false;
  }

  std::string newBinaryPath = entry.resolvedBinaryPath;
  if (gpu_device_ != nullptr) {
    SDL_GPUShader* newGpuShader = CreateGpuShaderFromPlan(
        entry.id, entry.options, newReflection ? &*newReflection : nullptr, reloadPlan, newBinaryPath);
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
  entry.effectiveSamplers = reloadPlan.numSamplers;
  entry.effectiveUniformBuffers = reloadPlan.numUniformBuffers;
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
        slot.uniforms.Reset(sh.reflection->uniformBlockSize);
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
  dst.uniforms = src.uniforms;
  dst.uniforms.dirty = (dst.uniforms.size > 0U);
  dst.extraSamplers = src.extraSamplers;
  dst.extraSamplerCount = src.extraSamplerCount;
  dst.hasAssetSampler = src.hasAssetSampler;
  dst.stateDirty = true;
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

float MaterialRegistry::SanitizeBloomScale(const float scale) noexcept {
  return std::isfinite(scale) ? std::clamp(scale, kMinBloomResolutionScale, kMaxBloomResolutionScale)
                              : kDefaultBloomResolutionScale;
}

void MaterialRegistry::SetWorldPostProcess(const MaterialId id, const unsigned int maxWorldLayer) noexcept {
  const MaterialId prevWorld = world_post_material_id_;
  world_post_material_id_ = id;
  world_post_max_layer_ = maxWorldLayer;
  if (bloom_config_.fuseWithWorldPost && prevWorld != kDefaultMaterialId && prevWorld != id) {
    ClearRawTextureSlotIfSet(prevWorld, bloom_config_.worldPostBloomSlot);
  }
}

void MaterialRegistry::SetBloomConfig(const BloomConfig& cfg) noexcept {
  const BloomConfig prev = bloom_config_;
  bloom_config_ = cfg;
  bloom_config_.resolutionScale = SanitizeBloomScale(cfg.resolutionScale);
  bloom_config_.worldPostBloomSlot =
      static_cast<std::uint8_t>(std::min<std::size_t>(cfg.worldPostBloomSlot, kMaxExtraSamplers - 1U));
  if (prev.compositeMat != kDefaultMaterialId &&
      (prev.compositeMat != bloom_config_.compositeMat || !bloom_config_.enabled ||
       (!prev.fuseWithWorldPost && bloom_config_.fuseWithWorldPost))) {
    ClearRawTextureSlotIfSet(prev.compositeMat, 0U);
  }
  if (prev.fuseWithWorldPost && world_post_material_id_ != kDefaultMaterialId &&
      (!bloom_config_.fuseWithWorldPost || prev.worldPostBloomSlot != bloom_config_.worldPostBloomSlot)) {
    ClearRawTextureSlotIfSet(world_post_material_id_, prev.worldPostBloomSlot);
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
  return IsValidMaterial(id) && materials_[id].uniforms.WriteFloat(byteOffset, v0);
}

bool MaterialRegistry::SetUniformVec2(const MaterialId id, const std::uint32_t byteOffset, const float x,
                                      const float y) noexcept {
  return IsValidMaterial(id) && materials_[id].uniforms.WriteVec2(byteOffset, x, y);
}

bool MaterialRegistry::SetUniformVec4(const MaterialId id, const std::uint32_t byteOffset, const float x, const float y,
                                      const float z, const float w) noexcept {
  return IsValidMaterial(id) && materials_[id].uniforms.WriteVec4(byteOffset, x, y, z, w);
}

bool MaterialRegistry::SetUniformBytes(const MaterialId id, const std::uint32_t byteOffset, const void* data,
                                       const std::uint32_t size) noexcept {
  return IsValidMaterial(id) && materials_[id].uniforms.WriteBytes(byteOffset, data, size);
}

const std::uint8_t* MaterialRegistry::GetUniformBytes(const MaterialId id, std::uint32_t* outSize) const noexcept {
  if (!IsValidMaterial(id)) {
    if (outSize != nullptr) *outSize = 0U;
    return nullptr;
  }
  const MaterialSlot& slot = materials_[id];
  if (outSize != nullptr) *outSize = slot.uniforms.size;
  return slot.uniforms.data.data();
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
    static_cast<void>(std::fputs("MaterialRegistry::WarnParamOnce: failed to emit parameter warning\n", stderr));
  }
}

bool MaterialRegistry::WriteReflectedParam(const MaterialId id, const std::string_view name,
                                           const ShaderUniformType expectedType, const void* data,
                                           const std::uint32_t size) noexcept {
  if (!IsValidMaterial(id) || data == nullptr || size == 0U) return false;
  const ShaderEntry& sh = shaders_[materials_[id].shaderHandle - 1];
  std::string detail{};
  const MaterialPlanStatus status = materials_[id].uniforms.WriteReflected(sh.reflection ? &*sh.reflection : nullptr,
                                                                           name, expectedType, data, size, &detail);
  if (status != MaterialPlanStatus::Ok) {
    if (!detail.empty()) {
      WarnParamOnce(sh.id, name, detail);
    }
    return false;
  }
  return true;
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
  std::uint32_t extraSlot = 0U;
  std::string detail{};
  const MaterialPlanStatus status =
      ResolveExtraSamplerSlot(sh.reflection ? &*sh.reflection : nullptr, name, extraSlot, &detail);
  if (status != MaterialPlanStatus::Ok) {
    if (!detail.empty()) {
      WarnParamOnce(sh.id, name, detail);
    }
    return false;
  }
  return SetMaterialTexture(id, extraSlot, textureAssetId, scaleMode);
}

MaterialPlan MaterialRegistry::BuildMaterialPlanForSlot(const MaterialSlot& slot, const bool requireGpuShader) const {
  if (!slot.inUse || slot.shaderHandle == 0 || slot.shaderHandle > shaders_.size() ||
      !shaders_[slot.shaderHandle - 1].valid) {
    MaterialPlan invalid{};
    invalid.status = MaterialPlanStatus::InvalidShaderId;
    invalid.error = "material references an invalid or inactive shader handle.";
    return invalid;
  }
  const ShaderEntry& sh = shaders_[slot.shaderHandle - 1];
  MaterialPlanInput input{};
  input.shaderId = sh.id;
  input.effectiveSamplers = sh.effectiveSamplers;
  input.effectiveUniformBuffers = sh.effectiveUniformBuffers;
  input.reflection = sh.reflection ? &*sh.reflection : nullptr;
  input.uniforms = &slot.uniforms;
  input.extraSamplers = ToSamplerPlanSpecs(slot);
  input.hasShaderBinary = !requireGpuShader || (sh.gpuShader != nullptr);
  return BuildMaterialPlan(input);
}

MaterialPlan MaterialRegistry::PlanMaterial(const MaterialId id) const {
  if (!IsValidMaterial(id)) {
    MaterialPlan invalid{};
    invalid.status = MaterialPlanStatus::InvalidShaderId;
    invalid.error = "invalid material id.";
    return invalid;
  }
  return BuildMaterialPlanForSlot(materials_[id], false);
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
    const MaterialSlot& slot, const MaterialPlan& plan,
    std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers>& bindings) {
  for (std::uint32_t i = 0; i < plan.samplerBindingCount; ++i) {
    const auto& planned = plan.samplerBindings[i];
    const auto& spec = slot.extraSamplers[planned.extraSlot];
    SDL_Texture* sdlTex = ResolveExtraSamplerSdlTexture(assets_, spec.rawTexture, planned.textureAssetId);
    if (sdlTex == nullptr) return false;
    auto* gpuTex = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(sdlTex), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    SDL_GPUSampler* sampler = GetOrCreateSampler(ToSdlScaleMode(planned.scaleMode));
    if (gpuTex == nullptr || sampler == nullptr) {
      const std::string label = planned.textureAssetId.empty() ? std::string("<raw>") : planned.textureAssetId;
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

  const MaterialPlan plan = BuildMaterialPlanForSlot(slot, true);
  if (!plan.Ok()) {
    Logger::Error("MaterialRegistry::RebuildMaterialGpuState: " + plan.error);
    return false;
  }

  std::array<SDL_GPUTextureSamplerBinding, kMaxExtraSamplers> bindings{};
  if (!CollectExtraSamplerBindings(slot, plan, bindings)) return false;

  const ShaderEntry& sh = shaders_[slot.shaderHandle - 1];
  SDL_GPURenderStateCreateInfo stateInfo{};
  stateInfo.fragment_shader = sh.gpuShader;
  stateInfo.num_sampler_bindings = static_cast<Sint32>(plan.samplerBindingCount);
  stateInfo.sampler_bindings = (plan.samplerBindingCount > 0U) ? bindings.data() : nullptr;

  slot.gpuRenderState = SDL_CreateGPURenderState(renderer, &stateInfo);
  if (slot.gpuRenderState == nullptr) {
    Logger::Error("MaterialRegistry::RebuildMaterialGpuState: SDL_CreateGPURenderState failed: " +
                  std::string(SDL_GetError()));
    return false;
  }

  slot.boundTextureGen = (assets_ != nullptr) ? assets_->TextureGeneration() : 0U;
  slot.stateDirty = false;
  slot.uniforms.dirty = (plan.uniformUploadSize > 0U);
#ifdef OCTARINE_PROFILING
  ++frame_stats_.gpuStateRebuilds;
#endif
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

  const ShaderEntry& sh = shaders_[slot.shaderHandle - 1];
  if (slot.uniforms.dirty && slot.uniforms.size > 0U && sh.effectiveUniformBuffers > 0U) {
    SDL_SetGPURenderStateFragmentUniforms(slot.gpuRenderState, 0U, slot.uniforms.data.data(), slot.uniforms.size);
    slot.uniforms.dirty = false;
#ifdef OCTARINE_PROFILING
    ++frame_stats_.uboUploads;
    frame_stats_.uboUploadBytes += slot.uniforms.size;
#endif
  }

  if (active_material_id_ != id) {
    SDL_SetGPURenderState(renderer, slot.gpuRenderState);
    active_material_id_ = id;
#ifdef OCTARINE_PROFILING
    ++frame_stats_.gpuStateBinds;
#endif
  }
}

void MaterialRegistry::ResetMaterial(SDL_Renderer* renderer) noexcept {
  if (gpu_device_ != nullptr && renderer != nullptr && active_material_id_ != kDefaultMaterialId) {
    SDL_SetGPURenderState(renderer, nullptr);
#ifdef OCTARINE_PROFILING
    ++frame_stats_.gpuStateBinds;
#endif
  }
  active_material_id_ = kDefaultMaterialId;
}
