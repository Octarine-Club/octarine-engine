#include "Renderer/MaterialPlan.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace {

constexpr std::uint32_t kMaxUniformBytesU32 = static_cast<std::uint32_t>(kMaterialMaxUniformBytes);
constexpr std::uint32_t kMaxExtraSamplersU32 = static_cast<std::uint32_t>(kMaterialMaxExtraSamplers);
constexpr std::uint32_t kMaxTotalSamplersU32 = static_cast<std::uint32_t>(kMaterialMaxTotalSamplers);

void SetOptionalDetail(std::string* outDetail, const std::string_view message) noexcept {
  if (outDetail == nullptr) return;
  try {
    outDetail->assign(message);
  } catch (...) {
    outDetail->clear();
  }
}

void SetOptionalDetailTypeMismatch(std::string* outDetail, const ShaderUniformType declared,
                                   const ShaderUniformType passed) noexcept {
  if (outDetail == nullptr) return;
  try {
    outDetail->clear();
    outDetail->append("type mismatch: shader declares '");
    outDetail->append(ShaderUniformTypeName(declared));
    outDetail->append("', caller passed '");
    outDetail->append(ShaderUniformTypeName(passed));
    outDetail->append("'.");
  } catch (...) {
    outDetail->clear();
  }
}

bool ValidateSingleReflectionSampler(const ShaderSamplerDesc& s, const std::uint32_t expectedExtra,
                                     std::unordered_set<std::string_view>& seenNames, std::uint32_t& seenExtraSlotsMask,
                                     ShaderReflectionValidation& out) {
  if (!s.name.empty() && !seenNames.insert(s.name).second) {
    out.status = MaterialPlanStatus::DuplicateSamplerName;
    out.error = "duplicate sampler name '" + s.name + "'.";
    return false;
  }
  if (s.isPrimary) {
    if (s.binding != 0U) {
      out.status = MaterialPlanStatus::InvalidPrimarySampler;
      out.error = "primary sampler must use binding 0.";
      return false;
    }
    return true;
  }
  if (s.binding == 0U) {
    out.status = MaterialPlanStatus::InvalidPrimarySampler;
    out.error = "extra sampler cannot claim primary binding 0.";
    return false;
  }
  if (s.extraSlot >= kMaxExtraSamplersU32 || s.extraSlot >= expectedExtra) {
    out.status = MaterialPlanStatus::OutOfRangeExtraSamplerSlot;
    out.error = "extra sampler slot " + std::to_string(s.extraSlot) + " is out of range.";
    return false;
  }
  const std::uint32_t bit = 1U << s.extraSlot;
  if ((seenExtraSlotsMask & bit) != 0U) {
    out.status = MaterialPlanStatus::DuplicateExtraSamplerSlot;
    out.error = "duplicate extra sampler slot " + std::to_string(s.extraSlot) + ".";
    return false;
  }
  seenExtraSlotsMask |= bit;
  return true;
}

bool ValidateReflectionSamplers(const ShaderReflection& reflection, const std::uint32_t expectedExtra,
                                ShaderReflectionValidation& out) {
  std::unordered_set<std::string_view> seenNames;
  std::uint32_t seenExtraSlotsMask = 0U;
  for (const auto& s : reflection.samplers) {
    if (!ValidateSingleReflectionSampler(s, expectedExtra, seenNames, seenExtraSlotsMask, out)) {
      return false;
    }
  }
  return true;
}

bool ValidateSingleUniformField(const ShaderUniformField& field, const std::uint32_t blockSize,
                                std::unordered_set<std::string_view>& seenNames,
                                std::array<bool, kMaterialMaxUniformBytes>& occupied, ShaderReflectionValidation& out) {
  if (field.name.empty()) {
    out.status = MaterialPlanStatus::UnknownUniformField;
    out.error = "uniform field has empty name.";
    return false;
  }
  if (!seenNames.insert(field.name).second) {
    out.status = MaterialPlanStatus::DuplicateUniformField;
    out.error = "duplicate uniform field '" + field.name + "'.";
    return false;
  }
  const std::uint32_t expectedSize = UniformTypeByteSize(field.type);
  const std::uint32_t expectedAlign = UniformTypeStd140Alignment(field.type);
  if (expectedSize == 0U || field.size != expectedSize) {
    out.status = MaterialPlanStatus::InvalidUniformFieldSize;
    out.error = "uniform field '" + field.name + "' size mismatch.";
    return false;
  }
  if (expectedAlign == 0U || (field.offset % expectedAlign) != 0U) {
    out.status = MaterialPlanStatus::MisalignedUniformField;
    out.error = "uniform field '" + field.name + "' is misaligned for std140.";
    return false;
  }
  if (!UniformRangeFits(field.offset, field.size, blockSize)) {
    out.status = MaterialPlanStatus::UniformFieldOutOfBounds;
    out.error = "uniform field '" + field.name + "' exceeds uniform block bounds.";
    return false;
  }
  for (std::uint32_t b = 0U; b < field.size; ++b) {
    if (occupied[field.offset + b]) {
      out.status = MaterialPlanStatus::OverlappingUniformFields;
      out.error = "uniform field '" + field.name + "' overlaps another field.";
      return false;
    }
    occupied[field.offset + b] = true;
  }
  return true;
}

bool ValidateReflectionUniforms(const ShaderReflection& reflection, ShaderReflectionValidation& out) {
  if (reflection.uniformBlockSize > kMaxUniformBytesU32) {
    out.status = MaterialPlanStatus::UniformBlockTooLarge;
    out.error = "uniform block size exceeds 256 bytes.";
    return false;
  }
  if ((reflection.uniformBlockSize % 16U) != 0U) {
    out.status = MaterialPlanStatus::UniformBlockUnaligned;
    out.error = "uniform block size must be a multiple of 16 bytes.";
    return false;
  }
  std::unordered_set<std::string_view> seenNames;
  std::array<bool, kMaterialMaxUniformBytes> occupied{};
  for (const auto& field : reflection.fields) {
    if (!ValidateSingleUniformField(field, reflection.uniformBlockSize, seenNames, occupied, out)) {
      return false;
    }
  }
  out.normalizedUniformBlockSize = reflection.uniformBlockSize;
  return true;
}

bool ValidateUniformFieldForCopy(const ShaderUniformField& field) noexcept {
  const std::uint32_t expectedSize = UniformTypeByteSize(field.type);
  const std::uint32_t expectedAlign = UniformTypeStd140Alignment(field.type);
  if (expectedSize == 0U || field.size != expectedSize) return false;
  if (expectedAlign == 0U || (field.offset % expectedAlign) != 0U) return false;
  return UniformRangeFits(field.offset, field.size, kMaxUniformBytesU32);
}

MaterialPlanStatus ApplyRawUniformProperty(const MaterialPropertyEntry& entry,
                                           MaterialUniformBuffer& uniforms) noexcept {
  const std::uint32_t expectedSize = UniformTypeByteSize(entry.uniformType);
  const std::uint32_t expectedAlign = UniformTypeStd140Alignment(entry.uniformType);
  if (expectedSize == 0U || entry.rawByteSize != expectedSize || entry.rawByteSize > entry.rawBytes.size()) {
    return MaterialPlanStatus::InvalidUniformFieldSize;
  }
  if (expectedAlign == 0U || (entry.byteOffset % expectedAlign) != 0U) {
    return MaterialPlanStatus::MisalignedUniformField;
  }
  if (!UniformRangeFits(entry.byteOffset, entry.rawByteSize, kMaxUniformBytesU32)) {
    return MaterialPlanStatus::UniformFieldOutOfBounds;
  }
  return uniforms.WriteBytes(entry.byteOffset, entry.rawBytes.data(), entry.rawByteSize)
             ? MaterialPlanStatus::Ok
             : MaterialPlanStatus::InvalidUniformWrite;
}

MaterialPlanStatus ApplySingleProperty(const ShaderReflection* reflection, const MaterialPropertyEntry& entry,
                                       MaterialUniformBuffer& uniforms,
                                       std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers>& extraSamplers,
                                       std::string& detail) {
  switch (entry.kind) {
    case MaterialPropertyKind::NamedUniform: {
      if (entry.rawByteSize == 0U || entry.rawByteSize > entry.rawBytes.size()) {
        detail = "invalid uniform payload byte size.";
        return MaterialPlanStatus::InvalidUniformFieldSize;
      }
      return uniforms.WriteReflected(reflection, entry.name, entry.uniformType, entry.rawBytes.data(),
                                     entry.rawByteSize, &detail);
    }
    case MaterialPropertyKind::RawUniform:
      return ApplyRawUniformProperty(entry, uniforms);
    case MaterialPropertyKind::NamedSampler: {
      std::uint32_t slotIdx = 0U;
      const auto st = ResolveExtraSamplerSlot(reflection, entry.name, slotIdx, &detail);
      if (st != MaterialPlanStatus::Ok) return st;
      auto& spec = extraSamplers[slotIdx];
      spec.textureAssetId = entry.useRawTexture ? std::string{} : entry.textureAssetId;
      spec.scaleMode = entry.scaleMode;
      spec.hasRawTexture = entry.useRawTexture;
      spec.active = entry.useRawTexture || !entry.textureAssetId.empty();
      return MaterialPlanStatus::Ok;
    }
    case MaterialPropertyKind::IndexedSampler: {
      if (entry.extraSlot >= kMaxExtraSamplersU32) {
        detail = "extra sampler slot out of range.";
        return MaterialPlanStatus::OutOfRangeExtraSamplerSlot;
      }
      auto& spec = extraSamplers[entry.extraSlot];
      spec.textureAssetId = entry.useRawTexture ? std::string{} : entry.textureAssetId;
      spec.scaleMode = entry.scaleMode;
      spec.hasRawTexture = entry.useRawTexture;
      spec.active = entry.useRawTexture || !entry.textureAssetId.empty();
      return MaterialPlanStatus::Ok;
    }
  }
  detail = "unknown material property kind.";
  return MaterialPlanStatus::InvalidUniformWrite;
}

bool PopulatePlannedSamplers(const MaterialPlanInput& input, const MaterialSamplerSummary& summary,
                             MaterialPlan& plan) {
  for (std::uint32_t i = 0U; i < summary.extraSamplerCount; ++i) {
    const auto& spec = input.extraSamplers[i];
    if (!spec.hasRawTexture && spec.textureAssetId.empty()) {
      plan.status = MaterialPlanStatus::MissingSamplerTexture;
      plan.error = "extra sampler slot " + std::to_string(i) + " has no asset id or raw texture.";
      return false;
    }
    plan.samplerBindings[i] = MaterialPlannedSampler{
        .extraSlot = i,
        .shaderBinding = i + 1U,
        .textureAssetId = spec.textureAssetId,
        .scaleMode = spec.scaleMode,
        .useRawTexture = spec.hasRawTexture,
    };
  }
  plan.samplerBindingCount = summary.extraSamplerCount;
  return true;
}

bool ValidateAndPlanUniformUpload(const MaterialPlanInput& input, MaterialPlan& plan) {
  if (input.uniforms == nullptr) return true;
  if (input.uniforms->size > kMaxUniformBytesU32) {
    plan.status = MaterialPlanStatus::UniformBlockTooLarge;
    plan.error = "material uniform buffer exceeds 256 bytes.";
    return false;
  }
  if (input.uniforms->size > 0U && input.effectiveUniformBuffers > 0U) {
    plan.uniformUploadSize = RoundUpUniformSize16(input.uniforms->size);
  }
  return true;
}

}  // namespace

const char* MaterialPlanStatusName(const MaterialPlanStatus status) noexcept {
  switch (status) {
    case MaterialPlanStatus::Ok:
      return "ok";
    case MaterialPlanStatus::InvalidShaderId:
      return "invalid_shader_id";
    case MaterialPlanStatus::InvalidShaderBinary:
      return "invalid_shader_binary";
    case MaterialPlanStatus::TooManySamplers:
      return "too_many_samplers";
    case MaterialPlanStatus::SamplerCountMismatch:
      return "sampler_count_mismatch";
    case MaterialPlanStatus::NonContiguousExtraSampler:
      return "non_contiguous_extra_sampler";
    case MaterialPlanStatus::DuplicateExtraSamplerSlot:
      return "duplicate_extra_sampler_slot";
    case MaterialPlanStatus::OutOfRangeExtraSamplerSlot:
      return "out_of_range_extra_sampler_slot";
    case MaterialPlanStatus::DuplicateSamplerName:
      return "duplicate_sampler_name";
    case MaterialPlanStatus::InvalidPrimarySampler:
      return "invalid_primary_sampler";
    case MaterialPlanStatus::UnknownSamplerName:
      return "unknown_sampler_name";
    case MaterialPlanStatus::MissingSamplerTexture:
      return "missing_sampler_texture";
    case MaterialPlanStatus::UniformBlockTooLarge:
      return "uniform_block_too_large";
    case MaterialPlanStatus::UniformBlockUnaligned:
      return "uniform_block_unaligned";
    case MaterialPlanStatus::DuplicateUniformField:
      return "duplicate_uniform_field";
    case MaterialPlanStatus::InvalidUniformFieldSize:
      return "invalid_uniform_field_size";
    case MaterialPlanStatus::MisalignedUniformField:
      return "misaligned_uniform_field";
    case MaterialPlanStatus::UniformFieldOutOfBounds:
      return "uniform_field_out_of_bounds";
    case MaterialPlanStatus::OverlappingUniformFields:
      return "overlapping_uniform_fields";
    case MaterialPlanStatus::MissingReflection:
      return "missing_reflection";
    case MaterialPlanStatus::UnknownUniformField:
      return "unknown_uniform_field";
    case MaterialPlanStatus::UniformTypeMismatch:
      return "uniform_type_mismatch";
    case MaterialPlanStatus::InvalidUniformWrite:
      return "invalid_uniform_write";
  }
  return "unknown";
}

std::uint32_t RoundUpUniformSize16(const std::uint32_t bytes) noexcept {
  if (bytes == 0U) return 0U;
  if (bytes > std::numeric_limits<std::uint32_t>::max() - 15U) {
    return std::numeric_limits<std::uint32_t>::max() & ~15U;
  }
  return (bytes + 15U) & ~15U;
}

std::uint32_t UniformTypeByteSize(const ShaderUniformType type) noexcept {
  switch (type) {
    case ShaderUniformType::Float:
    case ShaderUniformType::Int:
    case ShaderUniformType::Uint:
      return 4U;
    case ShaderUniformType::Vec2:
    case ShaderUniformType::IVec2:
    case ShaderUniformType::UVec2:
      return 8U;
    case ShaderUniformType::Vec4:
    case ShaderUniformType::IVec4:
    case ShaderUniformType::UVec4:
      return 16U;
    case ShaderUniformType::Mat4:
      return 64U;
  }
  return 0U;
}

std::uint32_t UniformTypeStd140Alignment(const ShaderUniformType type) noexcept {
  switch (type) {
    case ShaderUniformType::Float:
    case ShaderUniformType::Int:
    case ShaderUniformType::Uint:
      return 4U;
    case ShaderUniformType::Vec2:
    case ShaderUniformType::IVec2:
    case ShaderUniformType::UVec2:
      return 8U;
    case ShaderUniformType::Vec4:
    case ShaderUniformType::IVec4:
    case ShaderUniformType::UVec4:
    case ShaderUniformType::Mat4:
      return 16U;
  }
  return 0U;
}

bool UniformRangeFits(const std::uint32_t offset, const std::uint32_t size, const std::uint32_t limit) noexcept {
  return offset <= limit && size <= (limit - offset);
}

void MaterialUniformBuffer::Reset(const std::uint32_t initialBlockSize) noexcept {
  data.fill(0U);
  const std::uint32_t clamped = std::min(initialBlockSize, kMaxUniformBytesU32);
  size = RoundUpUniformSize16(clamped);
  if (size > kMaxUniformBytesU32) {
    size = kMaxUniformBytesU32;
  }
  dirty = (size > 0U);
}

bool MaterialUniformBuffer::WriteBytes(const std::uint32_t byteOffset, const void* const src,
                                       const std::uint32_t byteSize) noexcept {
  if (src == nullptr || byteSize == 0U) return false;
  if (!UniformRangeFits(byteOffset, byteSize, kMaxUniformBytesU32)) return false;

  const std::uint32_t requiredAlignedSize = RoundUpUniformSize16(byteOffset + byteSize);
  const bool sizeExpanded = requiredAlignedSize > size;
  if (sizeExpanded) {
    size = requiredAlignedSize;
  }

  std::uint8_t* dst = data.data() + byteOffset;
  if (std::memcmp(dst, src, byteSize) != 0 || sizeExpanded) {
    std::memcpy(dst, src, byteSize);
    dirty = true;
  }
  return true;
}

bool MaterialUniformBuffer::WriteFloat(const std::uint32_t byteOffset, const float v0) noexcept {
  if ((byteOffset % 4U) != 0U) return false;
  return WriteBytes(byteOffset, &v0, sizeof(float));
}

bool MaterialUniformBuffer::WriteVec2(const std::uint32_t byteOffset, const float x, const float y) noexcept {
  if ((byteOffset % 8U) != 0U) return false;
  const float vals[2] = {x, y};
  return WriteBytes(byteOffset, vals, sizeof(vals));
}

bool MaterialUniformBuffer::WriteVec4(const std::uint32_t byteOffset, const float x, const float y, const float z,
                                      const float w) noexcept {
  if ((byteOffset % 16U) != 0U) return false;
  const float vals[4] = {x, y, z, w};
  return WriteBytes(byteOffset, vals, sizeof(vals));
}

MaterialPlanStatus MaterialUniformBuffer::WriteReflected(const ShaderReflection* const reflection,
                                                         const std::string_view name,
                                                         const ShaderUniformType expectedType, const void* const src,
                                                         const std::uint32_t byteSize,
                                                         std::string* const outDetail) noexcept {
  if (src == nullptr || byteSize == 0U) return MaterialPlanStatus::InvalidUniformWrite;
  if (reflection == nullptr) {
    SetOptionalDetail(outDetail, "shader has no loaded .shader.json reflection metadata.");
    return MaterialPlanStatus::MissingReflection;
  }
  const ShaderUniformField* field = reflection->FindField(name);
  if (field == nullptr) {
    SetOptionalDetail(outDetail, "unknown uniform parameter.");
    return MaterialPlanStatus::UnknownUniformField;
  }
  const std::uint32_t canonicalSize = UniformTypeByteSize(expectedType);
  if (field->type != expectedType || field->size != byteSize || canonicalSize == 0U || byteSize != canonicalSize) {
    SetOptionalDetailTypeMismatch(outDetail, field->type, expectedType);
    return MaterialPlanStatus::UniformTypeMismatch;
  }
  const std::uint32_t align = UniformTypeStd140Alignment(expectedType);
  if (align == 0U || (field->offset % align) != 0U) {
    SetOptionalDetail(outDetail, "reflected field offset violates std140 alignment.");
    return MaterialPlanStatus::MisalignedUniformField;
  }
  if (!UniformRangeFits(field->offset, byteSize, kMaxUniformBytesU32)) {
    SetOptionalDetail(outDetail, "reflected field exceeds 256-byte uniform buffer.");
    return MaterialPlanStatus::UniformFieldOutOfBounds;
  }
  return WriteBytes(field->offset, src, byteSize) ? MaterialPlanStatus::Ok : MaterialPlanStatus::InvalidUniformWrite;
}

void MaterialUniformBuffer::RemapAcrossReload(const ShaderReflection& oldRefl,
                                              const ShaderReflection& newRefl) noexcept {
  alignas(16) std::array<std::uint8_t, kMaterialMaxUniformBytes> nextBuf{};
  for (const auto& newField : newRefl.fields) {
    const auto* oldField = oldRefl.FindField(newField.name);
    if (oldField == nullptr || oldField->type != newField.type || oldField->size != newField.size) continue;
    if (!ValidateUniformFieldForCopy(*oldField) || !ValidateUniformFieldForCopy(newField)) continue;
    std::memcpy(nextBuf.data() + newField.offset, data.data() + oldField->offset, newField.size);
  }
  data = nextBuf;
  const std::uint32_t clamped = std::min(newRefl.uniformBlockSize, kMaxUniformBytesU32);
  size = RoundUpUniformSize16(clamped);
  if (size > kMaxUniformBytesU32) {
    size = kMaxUniformBytesU32;
  }
  dirty = (size > 0U);
}

MaterialSamplerSummary SummarizeExtraSamplers(
    const std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers>& slots) noexcept {
  MaterialSamplerSummary summary{};
  for (std::uint32_t i = 0U; i < kMaxExtraSamplersU32; ++i) {
    if (slots[i].active) {
      summary.extraSamplerCount = i + 1U;
      if (!slots[i].hasRawTexture) {
        summary.hasAssetSampler = true;
      }
    }
  }
  for (std::uint32_t i = 0U; i < summary.extraSamplerCount; ++i) {
    if (!slots[i].active) {
      summary.hasHole = true;
      summary.firstHoleIndex = i;
      break;
    }
  }
  return summary;
}

MaterialPlanStatus ResolveExtraSamplerSlot(const ShaderReflection* const reflection, const std::string_view name,
                                           std::uint32_t& outExtraSlot, std::string* const outDetail) {
  if (reflection == nullptr) {
    SetOptionalDetail(outDetail, "shader has no loaded .shader.json reflection metadata.");
    return MaterialPlanStatus::MissingReflection;
  }
  const ShaderSamplerDesc* desc = reflection->FindExtraSampler(name);
  if (desc == nullptr) {
    SetOptionalDetail(outDetail, "unknown extra sampler parameter.");
    return MaterialPlanStatus::UnknownSamplerName;
  }
  if (desc->extraSlot >= kMaxExtraSamplersU32) {
    SetOptionalDetail(outDetail, "extra sampler slot exceeds maximum (0..3).");
    return MaterialPlanStatus::OutOfRangeExtraSamplerSlot;
  }
  outExtraSlot = desc->extraSlot;
  return MaterialPlanStatus::Ok;
}

std::string StripShaderSuffix(const std::string_view rawPath) {
  std::string stem(rawPath);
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

MaterialShaderFormat DetectMaterialShaderFormatByPath(const std::string_view path) noexcept {
  if (path.ends_with(".msl")) return MaterialShaderFormat::Msl;
  if (path.ends_with(".metallib")) return MaterialShaderFormat::Metallib;
  if (path.ends_with(".spv")) return MaterialShaderFormat::Spirv;
  if (path.ends_with(".dxil")) return MaterialShaderFormat::Dxil;
  if (path.ends_with(".wgsl")) return MaterialShaderFormat::Wgsl;
  return MaterialShaderFormat::Invalid;
}

std::string_view MaterialShaderFormatKey(const MaterialShaderFormat format) noexcept {
  switch (format) {
    case MaterialShaderFormat::Msl:
      return "msl";
    case MaterialShaderFormat::Metallib:
      return "metallib";
    case MaterialShaderFormat::Spirv:
      return "spv";
    case MaterialShaderFormat::Dxil:
      return "dxil";
    case MaterialShaderFormat::Wgsl:
      return "wgsl";
    case MaterialShaderFormat::Invalid:
      break;
  }
  return "";
}

std::vector<ShaderFormatCandidate> BuildShaderFormatCandidates(const std::string_view rawPath,
                                                               const MaterialShaderFormat supportedFormats) {
  std::vector<ShaderFormatCandidate> list;
  const MaterialShaderFormat explicitFmt = DetectMaterialShaderFormatByPath(rawPath);
  if (explicitFmt != MaterialShaderFormat::Invalid &&
      (supportedFormats == MaterialShaderFormat::Invalid || HasShaderFormatFlag(supportedFormats, explicitFmt))) {
    list.push_back(ShaderFormatCandidate{std::string(rawPath), explicitFmt});
  }

  const std::string stem = StripShaderSuffix(rawPath);
  auto addIfSupported = [&](const MaterialShaderFormat fmt, const char* ext1, const char* ext2) {
    if (supportedFormats == MaterialShaderFormat::Invalid || HasShaderFormatFlag(supportedFormats, fmt)) {
      list.push_back(ShaderFormatCandidate{stem + ext1, fmt});
      list.push_back(ShaderFormatCandidate{stem + ext2, fmt});
    }
  };

  addIfSupported(MaterialShaderFormat::Msl, ".frag.msl", ".msl");
  addIfSupported(MaterialShaderFormat::Metallib, ".frag.metallib", ".metallib");
  addIfSupported(MaterialShaderFormat::Spirv, ".frag.spv", ".spv");
  addIfSupported(MaterialShaderFormat::Dxil, ".frag.dxil", ".dxil");
  addIfSupported(MaterialShaderFormat::Wgsl, ".frag.wgsl", ".wgsl");
  return list;
}

std::string ResolveShaderEntrypoint(const std::string_view overrideEntrypoint, const ShaderReflection* const reflection,
                                    const MaterialShaderFormat format) {
  if (!overrideEntrypoint.empty()) {
    return std::string(overrideEntrypoint);
  }
  if (reflection != nullptr) {
    if (const auto* backend = reflection->FindBackend(MaterialShaderFormatKey(format));
        backend != nullptr && !backend->entrypoint.empty()) {
      return backend->entrypoint;
    }
  }
  if (format == MaterialShaderFormat::Msl || format == MaterialShaderFormat::Metallib) {
    return "main0";
  }
  return "main";
}

ShaderReflectionValidation ValidateShaderReflection(const ShaderReflection& reflection) {
  ShaderReflectionValidation out{};
  out.effectiveSamplers = std::max(1U, reflection.numSamplers);
  if (out.effectiveSamplers > kMaxTotalSamplersU32) {
    out.status = MaterialPlanStatus::TooManySamplers;
    out.error = "shader declares " + std::to_string(reflection.numSamplers) + " samplers (max " +
                std::to_string(kMaxTotalSamplersU32) + ").";
    return out;
  }
  out.expectedExtraSamplers = out.effectiveSamplers - 1U;
  if (!ValidateReflectionSamplers(reflection, out.expectedExtraSamplers, out)) {
    return out;
  }
  (void)ValidateReflectionUniforms(reflection, out);
  return out;
}

ShaderCreatePlan BuildShaderCreatePlan(const ShaderCreatePlanInput& input) {
  ShaderCreatePlan plan{};
  if (input.shaderId.empty()) {
    plan.status = MaterialPlanStatus::InvalidShaderId;
    plan.error = "empty shaderId rejected.";
    return plan;
  }

  const bool defaultedPath = input.requestedPath.empty();
  plan.allowBareFallback = defaultedPath && (input.shaderId.find('/') == std::string_view::npos) &&
                           (input.shaderId.find('\\') == std::string_view::npos);
  plan.effectivePath = defaultedPath ? ("shaders/" + std::string(input.shaderId)) : std::string(input.requestedPath);
  plan.metaCandidatePath = StripShaderSuffix(plan.effectivePath) + ".shader.json";
  plan.candidates = BuildShaderFormatCandidates(plan.effectivePath, input.supportedFormats);

  if (input.reflection != nullptr) {
    const auto reflCheck = ValidateShaderReflection(*input.reflection);
    if (!reflCheck.Ok()) {
      plan.status = reflCheck.status;
      plan.error = reflCheck.error;
      return plan;
    }
    plan.numStorageTextures = input.reflection->numStorageTextures;
    plan.numStorageBuffers = input.reflection->numStorageBuffers;
    plan.initialUniformBlockSize = reflCheck.normalizedUniformBlockSize;
  }

  const std::uint32_t rawSamplers =
      input.numSamplersOverride.value_or(input.reflection != nullptr ? input.reflection->numSamplers : 1U);
  plan.numSamplers = std::max(1U, rawSamplers);
  if (plan.numSamplers > kMaxTotalSamplersU32) {
    plan.status = MaterialPlanStatus::TooManySamplers;
    plan.error = "shader requests " + std::to_string(plan.numSamplers) + " total samplers (max " +
                 std::to_string(kMaxTotalSamplersU32) + ").";
    return plan;
  }
  plan.expectedExtraSamplers = plan.numSamplers - 1U;
  plan.numUniformBuffers =
      input.numUniformBuffersOverride.value_or(input.reflection != nullptr ? input.reflection->numUniformBuffers : 1U);
  return plan;
}

ShaderBinaryPlan BuildShaderBinaryPlan(const ShaderCreatePlan& createPlan, const std::size_t codeSize,
                                       const MaterialShaderFormat format, const std::string_view overrideEntrypoint,
                                       const ShaderReflection* const reflection) {
  ShaderBinaryPlan out{};
  if (!createPlan.Ok()) {
    out.status = createPlan.status;
    out.error = createPlan.error;
    return out;
  }
  if (codeSize == 0U || format == MaterialShaderFormat::Invalid) {
    out.status = MaterialPlanStatus::InvalidShaderBinary;
    out.error = "shader binary is empty or has an invalid format.";
    return out;
  }
  out.codeSize = codeSize;
  out.format = format;
  out.entrypoint = ResolveShaderEntrypoint(overrideEntrypoint, reflection, format);
  out.numSamplers = createPlan.numSamplers;
  out.numStorageTextures = createPlan.numStorageTextures;
  out.numStorageBuffers = createPlan.numStorageBuffers;
  out.numUniformBuffers = createPlan.numUniformBuffers;
  return out;
}

MaterialPlan BuildMaterialPlan(const MaterialPlanInput& input) {
  MaterialPlan plan{};
  if (!input.hasShaderBinary) {
    plan.status = MaterialPlanStatus::InvalidShaderBinary;
    plan.error = "shader has no loaded binary handle.";
    return plan;
  }

  const std::uint32_t effectiveSamplers = std::max(1U, input.effectiveSamplers);
  if (effectiveSamplers > kMaxTotalSamplersU32) {
    plan.status = MaterialPlanStatus::TooManySamplers;
    plan.error = "shader '" + std::string(input.shaderId) + "' declares " + std::to_string(effectiveSamplers) +
                 " samplers (max " + std::to_string(kMaxTotalSamplersU32) + ").";
    return plan;
  }
  plan.expectedExtraSamplers = effectiveSamplers - 1U;

  if (input.reflection != nullptr) {
    const auto reflCheck = ValidateShaderReflection(*input.reflection);
    if (!reflCheck.Ok()) {
      plan.status = reflCheck.status;
      plan.error = reflCheck.error;
      return plan;
    }
  }

  const MaterialSamplerSummary summary = SummarizeExtraSamplers(input.extraSamplers);
  plan.hasAssetSampler = summary.hasAssetSampler;
  if (summary.hasHole) {
    plan.status = MaterialPlanStatus::NonContiguousExtraSampler;
    plan.error = "extra sampler slot " + std::to_string(summary.firstHoleIndex) +
                 " is unbound (bindings must be contiguous from 0.." + std::to_string(summary.extraSamplerCount - 1U) +
                 ").";
    return plan;
  }
  if (summary.extraSamplerCount != plan.expectedExtraSamplers) {
    plan.status = MaterialPlanStatus::SamplerCountMismatch;
    plan.error = "shader '" + std::string(input.shaderId) + "' declares " + std::to_string(effectiveSamplers) +
                 " total sampler(s) (requires " + std::to_string(plan.expectedExtraSamplers) +
                 " extra binding(s)), but material has " + std::to_string(summary.extraSamplerCount) + " bound.";
    return plan;
  }

  if (!PopulatePlannedSamplers(input, summary, plan)) {
    return plan;
  }
  (void)ValidateAndPlanUniformUpload(input, plan);
  return plan;
}

MaterialPropertyBatchResult ApplyMaterialPropertiesAndPlan(
    const MaterialPlanInput& baseInput, const std::vector<MaterialPropertyEntry>& entries,
    MaterialUniformBuffer& uniforms, std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers>& extraSamplers) {
  MaterialPropertyBatchResult res{};
  for (const auto& entry : entries) {
    std::string detail{};
    const auto status = ApplySingleProperty(baseInput.reflection, entry, uniforms, extraSamplers, detail);
    if (status == MaterialPlanStatus::Ok) {
      ++res.appliedCount;
    } else {
      ++res.rejectedCount;
      if (res.firstErrorStatus == MaterialPlanStatus::Ok) {
        res.firstErrorStatus = status;
        res.firstError = std::move(detail);
      }
    }
  }

  MaterialPlanInput planInput = baseInput;
  planInput.uniforms = &uniforms;
  planInput.extraSamplers = extraSamplers;
  res.finalPlan = BuildMaterialPlan(planInput);
  return res;
}
