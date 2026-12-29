#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Renderer/ShaderReflection.h"

inline constexpr std::size_t kMaterialMaxExtraSamplers = 4;
inline constexpr std::size_t kMaterialMaxTotalSamplers = 1 + kMaterialMaxExtraSamplers;
inline constexpr std::size_t kMaterialMaxUniformBytes = 256;

enum class MaterialScaleMode : std::uint8_t {
  Nearest = 0,
  Linear = 1,
};

enum class MaterialShaderFormat : std::uint8_t {
  Invalid = 0U,
  Msl = 1U << 0U,
  Metallib = 1U << 1U,
  Spirv = 1U << 2U,
  Dxil = 1U << 3U,
  Wgsl = 1U << 4U,
};

[[nodiscard]] constexpr MaterialShaderFormat operator|(MaterialShaderFormat a, MaterialShaderFormat b) noexcept {
  return static_cast<MaterialShaderFormat>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr MaterialShaderFormat operator&(MaterialShaderFormat a, MaterialShaderFormat b) noexcept {
  return static_cast<MaterialShaderFormat>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr bool HasShaderFormatFlag(MaterialShaderFormat mask, MaterialShaderFormat flag) noexcept {
  return (static_cast<std::uint8_t>(mask) & static_cast<std::uint8_t>(flag)) != 0U;
}

enum class MaterialPlanStatus : std::uint8_t {
  Ok = 0,
  InvalidShaderId,
  InvalidShaderBinary,
  TooManySamplers,
  SamplerCountMismatch,
  NonContiguousExtraSampler,
  DuplicateExtraSamplerSlot,
  OutOfRangeExtraSamplerSlot,
  DuplicateSamplerName,
  InvalidPrimarySampler,
  UnknownSamplerName,
  MissingSamplerTexture,
  UniformBlockTooLarge,
  UniformBlockUnaligned,
  DuplicateUniformField,
  InvalidUniformFieldSize,
  MisalignedUniformField,
  UniformFieldOutOfBounds,
  OverlappingUniformFields,
  MissingReflection,
  UnknownUniformField,
  UniformTypeMismatch,
  InvalidUniformWrite,
};

[[nodiscard]] const char* MaterialPlanStatusName(MaterialPlanStatus status) noexcept;

// Pure-CPU std140 uniform buffer packing and bounds utilities.
[[nodiscard]] std::uint32_t RoundUpUniformSize16(std::uint32_t bytes) noexcept;
[[nodiscard]] std::uint32_t UniformTypeByteSize(ShaderUniformType type) noexcept;
[[nodiscard]] std::uint32_t UniformTypeStd140Alignment(ShaderUniformType type) noexcept;
[[nodiscard]] bool UniformRangeFits(
    std::uint32_t offset, std::uint32_t size,
    std::uint32_t limit = static_cast<std::uint32_t>(kMaterialMaxUniformBytes)) noexcept;

struct alignas(16) MaterialUniformBuffer {
  alignas(16) std::array<std::uint8_t, kMaterialMaxUniformBytes> data{};
  std::uint32_t size = 0U;
  bool dirty = false;

  void Reset(std::uint32_t initialBlockSize = 0U) noexcept;
  [[nodiscard]] bool WriteBytes(std::uint32_t byteOffset, const void* src, std::uint32_t byteSize) noexcept;
  [[nodiscard]] bool WriteFloat(std::uint32_t byteOffset, float v0) noexcept;
  [[nodiscard]] bool WriteVec2(std::uint32_t byteOffset, float x, float y) noexcept;
  [[nodiscard]] bool WriteVec4(std::uint32_t byteOffset, float x, float y, float z, float w) noexcept;
  [[nodiscard]] MaterialPlanStatus WriteReflected(const ShaderReflection* reflection, std::string_view name,
                                                  ShaderUniformType expectedType, const void* src,
                                                  std::uint32_t byteSize, std::string* outDetail = nullptr) noexcept;
  void RemapAcrossReload(const ShaderReflection& oldRefl, const ShaderReflection& newRefl) noexcept;
};

struct MaterialSamplerSlotSpec {
  std::string textureAssetId{};
  MaterialScaleMode scaleMode = MaterialScaleMode::Nearest;
  bool hasRawTexture = false;
  bool active = false;
};

struct MaterialSamplerSummary {
  std::uint32_t extraSamplerCount = 0U;
  std::uint32_t firstHoleIndex = 0U;
  bool hasAssetSampler = false;
  bool hasHole = false;
};

[[nodiscard]] MaterialSamplerSummary SummarizeExtraSamplers(
    const std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers>& slots) noexcept;

[[nodiscard]] MaterialPlanStatus ResolveExtraSamplerSlot(const ShaderReflection* reflection, std::string_view name,
                                                         std::uint32_t& outExtraSlot, std::string* outDetail = nullptr);

struct ShaderFormatCandidate {
  std::string path{};
  MaterialShaderFormat format = MaterialShaderFormat::Invalid;
};

struct ShaderReflectionValidation {
  MaterialPlanStatus status = MaterialPlanStatus::Ok;
  std::string error{};
  std::uint32_t effectiveSamplers = 1U;
  std::uint32_t expectedExtraSamplers = 0U;
  std::uint32_t normalizedUniformBlockSize = 0U;

  [[nodiscard]] bool Ok() const noexcept { return status == MaterialPlanStatus::Ok; }
};

struct ShaderCreatePlanInput {
  std::string_view shaderId{};
  std::string_view requestedPath{};
  std::optional<std::uint32_t> numSamplersOverride{};
  std::optional<std::uint32_t> numUniformBuffersOverride{};
  std::string_view entrypointOverride{};
  const ShaderReflection* reflection = nullptr;
  MaterialShaderFormat supportedFormats = MaterialShaderFormat::Invalid;
};

struct ShaderCreatePlan {
  MaterialPlanStatus status = MaterialPlanStatus::Ok;
  std::string error{};
  std::string effectivePath{};
  std::string metaCandidatePath{};
  std::vector<ShaderFormatCandidate> candidates{};
  std::uint32_t numSamplers = 1U;
  std::uint32_t expectedExtraSamplers = 0U;
  std::uint32_t numStorageTextures = 0U;
  std::uint32_t numStorageBuffers = 0U;
  std::uint32_t numUniformBuffers = 1U;
  std::uint32_t initialUniformBlockSize = 0U;
  bool allowBareFallback = false;

  [[nodiscard]] bool Ok() const noexcept { return status == MaterialPlanStatus::Ok; }
};

struct ShaderBinaryPlan {
  MaterialPlanStatus status = MaterialPlanStatus::Ok;
  std::string error{};
  std::size_t codeSize = 0U;
  MaterialShaderFormat format = MaterialShaderFormat::Invalid;
  std::string entrypoint{};
  std::uint32_t numSamplers = 1U;
  std::uint32_t numStorageTextures = 0U;
  std::uint32_t numStorageBuffers = 0U;
  std::uint32_t numUniformBuffers = 1U;

  [[nodiscard]] bool Ok() const noexcept { return status == MaterialPlanStatus::Ok; }
};

[[nodiscard]] std::string StripShaderSuffix(std::string_view rawPath);
[[nodiscard]] MaterialShaderFormat DetectMaterialShaderFormatByPath(std::string_view path) noexcept;
[[nodiscard]] std::string_view MaterialShaderFormatKey(MaterialShaderFormat format) noexcept;
[[nodiscard]] std::vector<ShaderFormatCandidate> BuildShaderFormatCandidates(std::string_view rawPath,
                                                                             MaterialShaderFormat supportedFormats);
[[nodiscard]] std::string ResolveShaderEntrypoint(std::string_view overrideEntrypoint,
                                                  const ShaderReflection* reflection, MaterialShaderFormat format);
[[nodiscard]] ShaderReflectionValidation ValidateShaderReflection(const ShaderReflection& reflection);
[[nodiscard]] ShaderCreatePlan BuildShaderCreatePlan(const ShaderCreatePlanInput& input);
[[nodiscard]] ShaderBinaryPlan BuildShaderBinaryPlan(const ShaderCreatePlan& createPlan, std::size_t codeSize,
                                                     MaterialShaderFormat format, std::string_view overrideEntrypoint,
                                                     const ShaderReflection* reflection);

struct MaterialPlannedSampler {
  std::uint32_t extraSlot = 0U;
  std::uint32_t shaderBinding = 1U;
  std::string textureAssetId{};
  MaterialScaleMode scaleMode = MaterialScaleMode::Nearest;
  bool useRawTexture = false;
};

struct MaterialPlanInput {
  std::string_view shaderId{};
  std::uint32_t effectiveSamplers = 1U;
  std::uint32_t effectiveUniformBuffers = 1U;
  const ShaderReflection* reflection = nullptr;
  const MaterialUniformBuffer* uniforms = nullptr;
  std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers> extraSamplers{};
  bool hasShaderBinary = true;
};

struct MaterialPlan {
  MaterialPlanStatus status = MaterialPlanStatus::Ok;
  std::string error{};
  std::uint32_t expectedExtraSamplers = 0U;
  std::uint32_t samplerBindingCount = 0U;
  std::array<MaterialPlannedSampler, kMaterialMaxExtraSamplers> samplerBindings{};
  std::uint32_t uniformUploadSize = 0U;
  bool hasAssetSampler = false;

  [[nodiscard]] bool Ok() const noexcept { return status == MaterialPlanStatus::Ok; }
};

[[nodiscard]] MaterialPlan BuildMaterialPlan(const MaterialPlanInput& input);

enum class MaterialPropertyKind : std::uint8_t {
  NamedUniform = 0,
  RawUniform,
  NamedSampler,
  IndexedSampler,
};

struct MaterialPropertyEntry {
  MaterialPropertyKind kind = MaterialPropertyKind::NamedUniform;
  std::string name{};
  ShaderUniformType uniformType = ShaderUniformType::Float;
  std::uint32_t byteOffset = 0U;
  std::uint32_t extraSlot = 0U;
  std::array<std::uint8_t, 64> rawBytes{};
  std::uint32_t rawByteSize = 0U;
  std::string textureAssetId{};
  MaterialScaleMode scaleMode = MaterialScaleMode::Nearest;
  bool useRawTexture = false;
};

struct MaterialPropertyBatchResult {
  std::uint32_t appliedCount = 0U;
  std::uint32_t rejectedCount = 0U;
  MaterialPlanStatus firstErrorStatus = MaterialPlanStatus::Ok;
  std::string firstError{};
  MaterialPlan finalPlan{};
};

[[nodiscard]] MaterialPropertyBatchResult ApplyMaterialPropertiesAndPlan(
    const MaterialPlanInput& baseInput, const std::vector<MaterialPropertyEntry>& entries,
    MaterialUniformBuffer& uniforms, std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers>& extraSamplers);
