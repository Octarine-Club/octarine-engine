#include "Reflector.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

#include "spirv_reflect.h"

namespace octarine::shaderc {
namespace {

struct TypeInfo {
  std::string token{};
  std::uint32_t size = 0;
  std::uint32_t align = 0;
};

bool ClassifyTypeToken(const std::string& token, std::uint32_t& outSize, std::uint32_t& outAlign) {
  if (token == "float" || token == "int" || token == "uint") {
    outSize = 4;
    outAlign = 4;
    return true;
  }
  if (token == "vec2" || token == "ivec2" || token == "uvec2") {
    outSize = 8;
    outAlign = 8;
    return true;
  }
  if (token == "vec4" || token == "ivec4" || token == "uvec4") {
    outSize = 16;
    outAlign = 16;
    return true;
  }
  if (token == "mat4") {
    outSize = 64;
    outAlign = 16;
    return true;
  }
  return false;
}

bool ValidateFieldAlignment(const std::string& label, const std::string& fieldName, const std::string& typeToken,
                            const std::uint32_t offset, const std::uint32_t size, const std::uint32_t blockSize,
                            std::vector<std::string>& errors) {
  std::uint32_t expectedSize = 0;
  std::uint32_t expectedAlign = 0;
  if (!ClassifyTypeToken(typeToken, expectedSize, expectedAlign)) {
    errors.push_back(label + ": uniform '" + fieldName + "' has unsupported type '" + typeToken +
                     "' (vec3/ivec3/uvec3/bool are rejected for cross-API packing parity; use vec4 or scalars).");
    return false;
  }
  if (size != expectedSize) {
    errors.push_back(label + ": uniform '" + fieldName + "' (" + typeToken + ") has size " + std::to_string(size) +
                     ", expected " + std::to_string(expectedSize) + ".");
    return false;
  }
  if ((offset % expectedAlign) != 0U) {
    errors.push_back(label + ": uniform '" + fieldName + "' (" + typeToken + ") at offset " + std::to_string(offset) +
                     " is not " + std::to_string(expectedAlign) + "-byte aligned.");
    return false;
  }
  if (expectedSize > blockSize || offset > blockSize - expectedSize) {
    errors.push_back(label + ": uniform '" + fieldName + "' exceeds uniform block size (" + std::to_string(blockSize) +
                     ").");
    return false;
  }
  if (expectedSize <= 16U && (offset / 16U) != ((offset + expectedSize - 1U) / 16U)) {
    errors.push_back(label + ": uniform '" + fieldName + "' (" + typeToken + ") at offset " + std::to_string(offset) +
                     " crosses a 16-byte std140 boundary.");
    return false;
  }
  return true;
}

bool ValidateIoInterface(const SpvReflectShaderModule& mod, const std::string& label,
                         std::vector<std::string>& errors) {
  std::uint32_t inCount = 0;
  spvReflectEnumerateInputVariables(&mod, &inCount, nullptr);
  std::vector<SpvReflectInterfaceVariable*> inputs(inCount);
  spvReflectEnumerateInputVariables(&mod, &inCount, inputs.data());

  bool hasLoc0 = false;
  bool hasLoc1 = false;
  for (const auto* var : inputs) {
    if (var == nullptr || var->built_in != -1) continue;
    const auto* td = var->type_description;
    const std::uint32_t flags = td ? td->type_flags : 0U;
    const std::uint32_t comps = td ? td->traits.numeric.vector.component_count : 0U;
    const bool isFloat = (flags & SPV_REFLECT_TYPE_FLAG_FLOAT) != 0U;
    if (var->location == 0U) {
      hasLoc0 = true;
      if (!(isFloat && comps == 4U)) {
        errors.push_back(label + ": fragment input location 0 must be float4/vec4 (COLOR0).");
      }
    } else if (var->location == 1U) {
      hasLoc1 = true;
      if (!(isFloat && comps == 2U)) {
        errors.push_back(label + ": fragment input location 1 must be float2/vec2 (TEXCOORD0).");
      }
    } else if (var->location > 1U) {
      errors.push_back(label + ": unexpected fragment input at location " + std::to_string(var->location) +
                       " (SDL3 2D vertex shader only emits location 0 = color, location 1 = uv).");
    }
  }
  if (hasLoc1 && !hasLoc0) {
    errors.push_back(
        label +
        ": fragment shader uses input location 1 (uv) without location 0 (color); D3D12 requires location 0 to stay "
        "live so DXC does not pack TEXCOORD1 into register 0 (reference input.color in output).");
  }

  std::uint32_t outCount = 0;
  spvReflectEnumerateOutputVariables(&mod, &outCount, nullptr);
  std::vector<SpvReflectInterfaceVariable*> outputs(outCount);
  spvReflectEnumerateOutputVariables(&mod, &outCount, outputs.data());
  for (const auto* var : outputs) {
    if (var == nullptr || var->built_in != -1) continue;
    if (var->location != 0U) {
      errors.push_back(label + ": fragment output must target location 0 (SV_Target0), found location " +
                       std::to_string(var->location) + ".");
    }
  }
  return errors.empty();
}

std::string MapReflectType(const SpvReflectBlockVariable& member) {
  const auto* td = member.type_description;
  if (td == nullptr) return "unknown";
  if ((td->type_flags & SPV_REFLECT_TYPE_FLAG_BOOL) != 0U) return "bool";
  if ((td->type_flags & SPV_REFLECT_TYPE_FLAG_STRUCT) != 0U) return "struct";
  if ((td->type_flags & SPV_REFLECT_TYPE_FLAG_ARRAY) != 0U) return "array";

  const bool isFloat = (td->type_flags & SPV_REFLECT_TYPE_FLAG_FLOAT) != 0U;
  const bool isInt = (td->type_flags & SPV_REFLECT_TYPE_FLAG_INT) != 0U;
  const bool isSigned = isInt && td->traits.numeric.scalar.signedness != 0U;

  if ((td->type_flags & SPV_REFLECT_TYPE_FLAG_MATRIX) != 0U) {
    if (isFloat && td->traits.numeric.matrix.column_count == 4U && td->traits.numeric.matrix.row_count == 4U) {
      return "mat4";
    }
    return "matrix";
  }

  const std::uint32_t comps =
      (td->type_flags & SPV_REFLECT_TYPE_FLAG_VECTOR) != 0U ? td->traits.numeric.vector.component_count : 1U;
  const std::uint32_t width = td->traits.numeric.scalar.width;
  if (width != 32U) return "unsupported_width_" + std::to_string(width);

  if (isFloat) {
    if (comps == 1U) return "float";
    return "vec" + std::to_string(comps);
  }
  if (isInt) {
    if (comps == 1U) return isSigned ? "int" : "uint";
    return (isSigned ? "ivec" : "uvec") + std::to_string(comps);
  }
  return "unknown";
}

std::uint32_t RoundUp16(const std::uint32_t v) noexcept { return (v == 0U) ? 0U : ((v + 15U) & ~15U); }

struct SamplerPartitions {
  std::map<std::uint32_t, std::string> combined{};
  std::map<std::uint32_t, std::string> sampledImages{};
  std::set<std::uint32_t> samplers{};
};

bool IsSamplerDescriptorType(const SpvReflectDescriptorType dt) noexcept {
  return dt == SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || dt == SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
         dt == SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER;
}

SamplerPartitions PartitionSamplerBindings(const std::vector<SpvReflectDescriptorBinding*>& bindings,
                                           const std::string& label, std::vector<std::string>& errors) {
  SamplerPartitions parts{};
  for (const auto* b : bindings) {
    if (b == nullptr || !IsSamplerDescriptorType(b->descriptor_type)) continue;
    if (b->set != 2U) {
      errors.push_back(label + ": sampler/texture '" + (b->name ? b->name : "") + "' is in set " +
                       std::to_string(b->set) + ", expected set 2 (space2).");
      continue;
    }
    const std::string bname = (b->name != nullptr) ? b->name : ("sampler_" + std::to_string(b->binding));
    if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
      parts.combined[b->binding] = bname;
    } else if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
      parts.sampledImages[b->binding] = bname;
    } else {
      parts.samplers.insert(b->binding);
    }
  }
  return parts;
}

// Normalize combined and separate Texture2D/SamplerState pairs into unique logical slots.
std::map<std::uint32_t, std::string> MergeLogicalSamplers(const SamplerPartitions& parts, const std::string& label,
                                                          std::vector<std::string>& errors) {
  std::map<std::uint32_t, std::string> logical = parts.combined;
  for (const auto& [slot, name] : parts.sampledImages) {
    if (!parts.samplers.contains(slot)) {
      errors.push_back(label + ": Texture2D '" + name + "' at set 2, binding " + std::to_string(slot) +
                       " has no paired SamplerState at the same binding.");
    } else if (logical.contains(slot)) {
      errors.push_back(label + ": duplicate sampler slot at set 2, binding " + std::to_string(slot) + ".");
    } else {
      logical[slot] = name;
    }
  }
  for (const std::uint32_t slot : parts.samplers) {
    if (!parts.sampledImages.contains(slot) && !parts.combined.contains(slot)) {
      errors.push_back(label + ": SamplerState at set 2, binding " + std::to_string(slot) +
                       " has no paired Texture2D.");
    }
  }
  return logical;
}

void CollectSamplers(const std::vector<SpvReflectDescriptorBinding*>& bindings, const std::string& label,
                     ReflectedShader& out, std::vector<std::string>& errors) {
  const auto parts = PartitionSamplerBindings(bindings, label, errors);
  const auto logical = MergeLogicalSamplers(parts, label, errors);

  if (logical.size() > kMaxSamplers) {
    errors.push_back(label + ": shader declares " + std::to_string(logical.size()) + " samplers (max " +
                     std::to_string(kMaxSamplers) + ": 1 primary + 4 extra).");
  }
  std::uint32_t expected = 0;
  for (const auto& [slot, name] : logical) {
    if (slot != expected) {
      errors.push_back(label + ": sampler bindings in set 2 must be contiguous starting at 0 (expected " +
                       std::to_string(expected) + ", found " + std::to_string(slot) + ").");
    }
    ReflectedSampler rs{};
    rs.name = name;
    rs.set = 2U;
    rs.binding = slot;
    rs.isPrimary = (slot == 0U);
    rs.extraSlot = (slot > 0U) ? (slot - 1U) : 0U;
    out.samplers.push_back(std::move(rs));
    expected = slot + 1U;
  }
  out.numSamplers = static_cast<std::uint32_t>(out.samplers.size());
}

void CollectUniformBufferBinding(const SpvReflectDescriptorBinding& b, const std::string& label, ReflectedShader& out,
                                 std::vector<std::string>& errors) {
  if (b.set != 3U) {
    const std::string name = (b.name != nullptr) ? b.name : "";
    errors.push_back(label + ": uniform buffer '" + name + "' is in set " + std::to_string(b.set) +
                     ", expected set 3 (space3).");
    return;
  }
  if (b.binding != 0U) {
    errors.push_back(label + ": v1 only supports a single uniform buffer at set 3, binding 0 (found binding " +
                     std::to_string(b.binding) + ").");
    return;
  }
  if (b.block.size > kMaxUniformBytes) {
    errors.push_back(label + ": uniform buffer size " + std::to_string(b.block.size) + " exceeds maximum " +
                     std::to_string(kMaxUniformBytes) + " bytes.");
    return;
  }
  const std::uint32_t paddedSize = RoundUp16(b.block.size);
  ReflectedUniformBuffer ubo{};
  ubo.name = (b.name != nullptr && b.name[0] != '\0') ? b.name : "Params";
  ubo.set = 3U;
  ubo.binding = 0U;
  ubo.size = paddedSize;

  for (std::uint32_t i = 0; i < b.block.member_count; ++i) {
    const auto& m = b.block.members[i];
    const std::string fname = (m.name != nullptr) ? m.name : ("field_" + std::to_string(i));
    const std::string token = MapReflectType(m);
    if (ValidateFieldAlignment(label, fname, token, m.offset, m.size, paddedSize, errors)) {
      ubo.fields.push_back(ReflectedField{fname, token, m.offset, m.size});
    }
  }
  std::ranges::sort(ubo.fields, [](const ReflectedField& a, const ReflectedField& b2) { return a.offset < b2.offset; });
  out.uniformBuffers.push_back(std::move(ubo));
}

void CollectUniformBuffers(const std::vector<SpvReflectDescriptorBinding*>& bindings, const std::string& label,
                           ReflectedShader& out, std::vector<std::string>& errors) {
  for (const auto* b : bindings) {
    if (b == nullptr || b->descriptor_type != SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
    CollectUniformBufferBinding(*b, label, out, errors);
  }
  out.numUniformBuffers = static_cast<std::uint32_t>(out.uniformBuffers.size());
}

bool HasNulInWords(const std::uint8_t* bytes, const std::size_t startWord, const std::size_t endWord) {
  if (startWord >= endWord) {
    return false;
  }
  const std::size_t startByte = startWord * 4U;
  const std::size_t byteLen = (endWord - startWord) * 4U;
  return std::memchr(bytes + startByte, 0, byteLen) != nullptr;
}

std::uint32_t ReadLe32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::size_t MinWordCountForOpcode(const std::uint16_t opcode) {
  switch (opcode) {
    case 2U:    // OpSourceContinued
    case 4U:    // OpSourceExtension
    case 10U:   // OpExtension
    case 17U:   // OpCapability
    case 19U:   // OpTypeVoid
    case 20U:   // OpTypeBool
    case 21U:   // OpTypeInt
    case 22U:   // OpTypeFloat
    case 23U:   // OpTypeVector
    case 24U:   // OpTypeMatrix
    case 26U:   // OpTypeSampler
    case 30U:   // OpTypeStruct
    case 31U:   // OpTypeOpaque
    case 33U:   // OpTypeFunction
    case 34U:   // OpTypeEvent
    case 35U:   // OpTypeDeviceEvent
    case 36U:   // OpTypeReserveId
    case 37U:   // OpTypeQueue
    case 38U:   // OpTypePipe
    case 248U:  // OpLabel
      return 2U;
    case 3U:   // OpSource
    case 5U:   // OpName
    case 7U:   // OpString
    case 11U:  // OpExtInstImport
    case 14U:  // OpMemoryModel
    case 16U:  // OpExecutionMode
    case 27U:  // OpTypeSampledImage
    case 29U:  // OpTypeRuntimeArray
    case 39U:  // OpTypeForwardPointer
    case 41U:  // OpConstantTrue
    case 42U:  // OpConstantFalse
    case 43U:  // OpConstant
    case 44U:  // OpConstantComposite
    case 45U:  // OpConstantSampler
    case 46U:  // OpConstantNull
    case 48U:  // OpSpecConstantTrue
    case 49U:  // OpSpecConstantFalse
    case 50U:  // OpSpecConstant
    case 51U:  // OpSpecConstantComposite
    case 52U:  // OpSpecConstantOp
    case 55U:  // OpFunctionParameter
    case 71U:  // OpDecorate
      return 3U;
    case 6U:    // OpMemberName
    case 15U:   // OpEntryPoint
    case 28U:   // OpTypeArray
    case 32U:   // OpTypePointer
    case 59U:   // OpVariable
    case 61U:   // OpLoad
    case 65U:   // OpAccessChain
    case 66U:   // OpInBoundsAccessChain
    case 72U:   // OpMemberDecorate
    case 124U:  // OpBitcast
      return 4U;
    case 54U:  // OpFunction
      return 5U;
    case 25U:  // OpTypeImage
      return 9U;
    default:
      return 1U;
  }
}

struct SpirvScanState {
  std::uint32_t idBound = 0U;
  bool hasEmbeddedSource = false;
  bool hasFragmentEntryPoint = false;
  bool inFunction = false;
  std::set<std::uint32_t> functionIds{};
  std::set<std::uint32_t> variableIds{};
  std::vector<std::uint32_t> entryPointFunctionIds{};
  std::vector<std::uint32_t> entryPointInterfaceIds{};
};

bool ScanEntryPoint(const std::uint8_t* raw, const std::size_t pos, const std::size_t endWord, SpirvScanState& state,
                    const std::string& label, std::vector<std::string>& errors) {
  constexpr std::uint32_t kExecutionModelFragment = 4U;
  const std::uint32_t execModel = ReadLe32(raw + (pos + 1U) * 4U);
  const std::uint32_t fnId = ReadLe32(raw + (pos + 2U) * 4U);
  if (fnId == 0U || fnId >= state.idBound) {
    errors.push_back(label + ": invalid OpEntryPoint function ID in SPIR-V.");
    return false;
  }
  const std::uint8_t* nameStart = raw + (pos + 3U) * 4U;
  const std::size_t maxNameBytes = (endWord - (pos + 3U)) * 4U;
  const auto* nulPos = static_cast<const std::uint8_t*>(std::memchr(nameStart, 0, maxNameBytes));
  if (nulPos == nullptr) {
    errors.push_back(label + ": unterminated entrypoint name in SPIR-V.");
    return false;
  }
  const std::size_t nameLenWithNul = static_cast<std::size_t>(nulPos - nameStart) + 1U;
  const std::size_t nameWords = (nameLenWithNul + 3U) / 4U;
  for (std::size_t w = pos + 3U + nameWords; w < endWord; ++w) {
    const std::uint32_t ifaceId = ReadLe32(raw + w * 4U);
    if (ifaceId == 0U || ifaceId >= state.idBound) {
      errors.push_back(label + ": invalid OpEntryPoint interface variable ID in SPIR-V.");
      return false;
    }
    state.entryPointInterfaceIds.push_back(ifaceId);
  }
  state.entryPointFunctionIds.push_back(fnId);
  if (execModel == kExecutionModelFragment) {
    state.hasFragmentEntryPoint = true;
  }
  return true;
}

bool RequireNulTerminated(const std::uint8_t* raw, const std::size_t startWord, const std::size_t endWord,
                          const std::string& label, const char* errMsg, std::vector<std::string>& errors) {
  if (!HasNulInWords(raw, startWord, endWord)) {
    errors.push_back(label + errMsg);
    return false;
  }
  return true;
}

bool ScanMemberInstruction(const std::uint8_t* raw, const std::size_t pos, const std::size_t endWord,
                           const bool requireNul, const std::string& label, std::vector<std::string>& errors) {
  constexpr std::uint32_t kMaxSafeMemberIndex = 1024U;
  if (ReadLe32(raw + (pos + 2U) * 4U) >= kMaxSafeMemberIndex) {
    errors.push_back(label + ": SPIR-V member index out of safe range.");
    return false;
  }
  if (requireNul && !HasNulInWords(raw, pos + 3U, endWord)) {
    errors.push_back(label + ": malformed OpMemberName in SPIR-V.");
    return false;
  }
  return true;
}

bool ScanFunctionStart(const std::uint8_t* raw, const std::size_t pos, SpirvScanState& state, const std::string& label,
                       std::vector<std::string>& errors) {
  if (state.inFunction) {
    errors.push_back(label + ": nested OpFunction without OpFunctionEnd.");
    return false;
  }
  state.inFunction = true;
  const std::uint32_t fnId = ReadLe32(raw + (pos + 2U) * 4U);
  if (fnId > 0U && fnId < state.idBound) {
    state.functionIds.insert(fnId);
  }
  return true;
}

bool ScanSpirvInstruction(const std::uint8_t* raw, const std::size_t pos, const std::size_t endWord,
                          const std::uint16_t opcode, SpirvScanState& state, const std::string& label,
                          std::vector<std::string>& errors) {
  constexpr std::uint16_t kOpSourceContinued = 2U;
  constexpr std::uint16_t kOpSource = 3U;
  constexpr std::uint16_t kOpSourceExtension = 4U;
  constexpr std::uint16_t kOpName = 5U;
  constexpr std::uint16_t kOpMemberName = 6U;
  constexpr std::uint16_t kOpString = 7U;
  constexpr std::uint16_t kOpExtension = 10U;
  constexpr std::uint16_t kOpExtInstImport = 11U;
  constexpr std::uint16_t kOpEntryPoint = 15U;
  constexpr std::uint16_t kOpFunction = 54U;
  constexpr std::uint16_t kOpFunctionEnd = 56U;
  constexpr std::uint16_t kOpVariable = 59U;
  constexpr std::uint16_t kOpMemberDecorate = 72U;

  switch (opcode) {
    case kOpSource:
      if (endWord - pos >= 5U) {
        if (!RequireNulTerminated(raw, pos + 4U, endWord, label, ": unterminated string in OpSource.", errors)) {
          return false;
        }
        state.hasEmbeddedSource = true;
      }
      return true;
    case kOpSourceContinued:
      if (!state.hasEmbeddedSource || !HasNulInWords(raw, pos + 1U, endWord)) {
        errors.push_back(label + ": malformed or orphaned OpSourceContinued.");
        return false;
      }
      return true;
    case kOpSourceExtension:
    case kOpExtension:
      return RequireNulTerminated(raw, pos + 1U, endWord, label, ": unterminated extension string in SPIR-V.", errors);
    case kOpName:
    case kOpString:
    case kOpExtInstImport:
      return RequireNulTerminated(raw, pos + 2U, endWord, label, ": unterminated name/string literal in SPIR-V.",
                                  errors);
    case kOpMemberName:
      return ScanMemberInstruction(raw, pos, endWord, true, label, errors);
    case kOpMemberDecorate:
      return ScanMemberInstruction(raw, pos, endWord, false, label, errors);
    case kOpEntryPoint:
      return ScanEntryPoint(raw, pos, endWord, state, label, errors);
    case kOpFunction:
      return ScanFunctionStart(raw, pos, state, label, errors);
    case kOpFunctionEnd:
      if (!state.inFunction) {
        errors.push_back(label + ": orphaned OpFunctionEnd.");
        return false;
      }
      state.inFunction = false;
      return true;
    case kOpVariable: {
      const std::uint32_t varId = ReadLe32(raw + (pos + 2U) * 4U);
      if (varId > 0U && varId < state.idBound) {
        state.variableIds.insert(varId);
      }
      return true;
    }
    default:
      return true;
  }
}

bool ValidateEntryPointReferences(const SpirvScanState& state, const std::string& label,
                                  std::vector<std::string>& errors) {
  if (state.inFunction) {
    errors.push_back(label + ": unterminated OpFunction in SPIR-V.");
    return false;
  }
  if (!state.hasFragmentEntryPoint) {
    errors.push_back(label + ": expected fragment shader stage.");
    return false;
  }
  for (const std::uint32_t fnId : state.entryPointFunctionIds) {
    if (!state.functionIds.contains(fnId)) {
      errors.push_back(label + ": OpEntryPoint references undefined function ID.");
      return false;
    }
  }
  for (const std::uint32_t varId : state.entryPointInterfaceIds) {
    if (!state.variableIds.contains(varId)) {
      errors.push_back(label + ": OpEntryPoint references undefined interface variable ID.");
      return false;
    }
  }
  return true;
}

// Pre-validate SPIR-V binary framing, minimum operand counts, NUL-terminated literal strings, and
// entrypoint ID references before invoking vendored SPIRV-Reflect, preventing OOB reads,
// null-derefs, and huge-bound OOM on malformed inputs.
bool ValidateSpirvFraming(const std::vector<std::uint8_t>& spirvBytes, const std::string& label,
                          std::vector<std::string>& errors) {
  constexpr std::uint32_t kSpirvMagic = 0x07230203U;
  constexpr std::uint32_t kMaxSafeBound = 1U << 18U;  // 262,144 IDs

  if (spirvBytes.size() < 20U || (spirvBytes.size() % 4U) != 0U) {
    errors.push_back(label + ": invalid SPIR-V binary size.");
    return false;
  }
  const std::uint8_t* raw = spirvBytes.data();
  if (ReadLe32(raw) != kSpirvMagic) {
    errors.push_back(label + ": invalid SPIR-V magic number.");
    return false;
  }
  const std::uint32_t idBound = ReadLe32(raw + 12U);
  if (idBound == 0U || idBound > kMaxSafeBound) {
    errors.push_back(label + ": SPIR-V ID bound out of safe range.");
    return false;
  }

  SpirvScanState state{};
  state.idBound = idBound;
  const std::size_t totalWords = spirvBytes.size() / 4U;
  std::size_t pos = 5U;
  while (pos < totalWords) {
    const std::uint32_t head = ReadLe32(raw + pos * 4U);
    const auto wordCount = static_cast<std::size_t>(head >> 16U);
    const auto opcode = static_cast<std::uint16_t>(head & 0xFFFFU);
    if (wordCount == 0U || wordCount > totalWords - pos || wordCount < MinWordCountForOpcode(opcode)) {
      errors.push_back(label + ": truncated or malformed SPIR-V instruction.");
      return false;
    }
    const std::size_t endWord = pos + wordCount;
    if (!ScanSpirvInstruction(raw, pos, endWord, opcode, state, label, errors)) {
      return false;
    }
    pos = endWord;
  }
  return ValidateEntryPointReferences(state, label, errors);
}

}  // namespace

bool ReflectAndValidateSpirv(const std::vector<std::uint8_t>& spirvBytes, const std::string& diagnosticLabel,
                             ReflectedShader& out, std::vector<std::string>& errors) {
  if (!ValidateSpirvFraming(spirvBytes, diagnosticLabel, errors)) {
    return false;
  }

  SpvReflectShaderModule mod{};
  if (spvReflectCreateShaderModule(spirvBytes.size(), spirvBytes.data(), &mod) != SPV_REFLECT_RESULT_SUCCESS) {
    errors.push_back(diagnosticLabel + ": SPIRV-Reflect failed to parse SPIR-V module.");
    return false;
  }

  const std::size_t errBefore = errors.size();
  if (mod.shader_stage != SPV_REFLECT_SHADER_STAGE_FRAGMENT_BIT) {
    errors.push_back(diagnosticLabel + ": expected fragment shader stage.");
  }

  ValidateIoInterface(mod, diagnosticLabel, errors);

  std::uint32_t bindCount = 0;
  spvReflectEnumerateDescriptorBindings(&mod, &bindCount, nullptr);
  std::vector<SpvReflectDescriptorBinding*> bindings(bindCount);
  spvReflectEnumerateDescriptorBindings(&mod, &bindCount, bindings.data());

  for (const auto* b : bindings) {
    if (b == nullptr) continue;
    if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
      ++out.numStorageTextures;
      if (b->set != 2U) errors.push_back(diagnosticLabel + ": storage texture must be in set 2.");
    } else if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
      ++out.numStorageBuffers;
      if (b->set != 2U) errors.push_back(diagnosticLabel + ": storage buffer must be in set 2.");
    }
  }

  CollectSamplers(bindings, diagnosticLabel, out, errors);
  CollectUniformBuffers(bindings, diagnosticLabel, out, errors);

  spvReflectDestroyShaderModule(&mod);
  return errors.size() == errBefore;
}

namespace {

void ValidateManualResources(const nlohmann::json& j, const std::string& label, std::vector<std::string>& errors) {
  if (!j.contains("resources") || !j["resources"].is_object()) {
    errors.push_back(label + ": missing 'resources' object.");
    return;
  }
  const auto& res = j["resources"];
  if (res.contains("num_samplers")) {
    if (!res["num_samplers"].is_number_unsigned()) {
      errors.push_back(label + ": resources.num_samplers must be an unsigned integer.");
    } else if (res["num_samplers"].get<std::uint64_t>() > kMaxSamplers) {
      errors.push_back(label + ": num_samplers exceeds " + std::to_string(kMaxSamplers) + ".");
    }
  }
  if (res.contains("num_uniform_buffers")) {
    if (!res["num_uniform_buffers"].is_number_unsigned()) {
      errors.push_back(label + ": resources.num_uniform_buffers must be an unsigned integer.");
    } else if (res["num_uniform_buffers"].get<std::uint64_t>() > 1ULL) {
      errors.push_back(label + ": v1 supports at most 1 uniform buffer.");
    }
  }
}

void ValidateManualField(const nlohmann::json& f, const std::string& label, const std::uint32_t blockSize,
                         std::vector<std::string>& errors) {
  if (!f.is_object()) {
    errors.push_back(label + ": uniform field entry must be an object.");
    return;
  }
  if (!f.contains("name") || !f["name"].is_string() || !f.contains("type") || !f["type"].is_string() ||
      !f.contains("offset") || !f["offset"].is_number_unsigned() || !f.contains("size") ||
      !f["size"].is_number_unsigned()) {
    errors.push_back(label + ": uniform field requires string 'name'/'type' and unsigned integer 'offset'/'size'.");
    return;
  }
  const auto offset64 = f["offset"].get<std::uint64_t>();
  const auto size64 = f["size"].get<std::uint64_t>();
  constexpr auto kMaxU32 = static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max());
  if (offset64 > kMaxU32 || size64 > kMaxU32) {
    errors.push_back(label + ": uniform field '" + f["name"].get<std::string>() +
                     "' offset or size exceeds 32-bit range.");
    return;
  }
  ValidateFieldAlignment(label, f["name"].get<std::string>(), f["type"].get<std::string>(),
                         static_cast<std::uint32_t>(offset64), static_cast<std::uint32_t>(size64), blockSize, errors);
}

void ValidateManualUniformBuffers(const nlohmann::json& j, const std::string& label, std::vector<std::string>& errors) {
  if (!j.contains("uniform_buffers")) return;
  if (!j["uniform_buffers"].is_array()) {
    errors.push_back(label + ": 'uniform_buffers' must be an array.");
    return;
  }
  for (const auto& ubo : j["uniform_buffers"]) {
    if (!ubo.is_object() || !ubo.contains("size") || !ubo["size"].is_number_unsigned()) {
      errors.push_back(label + ": uniform buffer entry must be an object with unsigned integer 'size'.");
      continue;
    }
    const auto bsize64 = ubo["size"].get<std::uint64_t>();
    if ((bsize64 % 16ULL) != 0ULL || bsize64 > kMaxUniformBytes) {
      errors.push_back(
          label + ": uniform buffer size must be a multiple of 16 and <= " + std::to_string(kMaxUniformBytes) + ".");
      continue;
    }
    const auto bsize = static_cast<std::uint32_t>(bsize64);
    if (ubo.contains("fields") && ubo["fields"].is_array()) {
      for (const auto& f : ubo["fields"]) {
        ValidateManualField(f, label, bsize, errors);
      }
    }
  }
}

}  // namespace

bool ValidateManualShaderJsonString(const std::string_view jsonText, const std::string& label,
                                    std::vector<std::string>& errors) {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(jsonText.begin(), jsonText.end());
  } catch (const std::exception& e) {
    errors.push_back(label + ": invalid JSON: " + e.what());
    return false;
  }
  if (!j.is_object()) {
    errors.push_back(label + ": root JSON value must be an object.");
    return false;
  }

  const std::size_t errBefore = errors.size();
  if (!j.contains("schema_version") || !j["schema_version"].is_number_integer() ||
      j["schema_version"].get<std::int64_t>() != kShaderJsonSchemaVersion) {
    errors.push_back(label + ": missing or unsupported schema_version (expected 1).");
  }
  if (!j.contains("name") || !j["name"].is_string() || j["name"].get<std::string>().empty()) {
    errors.push_back(label + ": missing non-empty string 'name'.");
  }
  ValidateManualResources(j, label, errors);
  ValidateManualUniformBuffers(j, label, errors);
  return errors.size() == errBefore;
}

bool ValidateManualShaderJson(const std::filesystem::path& jsonPath, std::vector<std::string>& errors) {
  std::ifstream in(jsonPath);
  if (!in) {
    errors.push_back(jsonPath.string() + ": failed to open file.");
    return false;
  }
  const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return ValidateManualShaderJsonString(content, jsonPath.string(), errors);
}

namespace {

bool TryParsePreservedBackend(const nlohmann::json& val, ReflectedBackend& out) {
  if (!val.is_object() || !val.contains("file") || !val["file"].is_string()) return false;
  out.file = val["file"].get<std::string>();
  if (out.file.empty()) return false;
  if (val.contains("entrypoint") && val["entrypoint"].is_string()) {
    out.entrypoint = val["entrypoint"].get<std::string>();
  }
  if (val.contains("override") && val["override"].is_boolean()) {
    out.isOverride = val["override"].get<bool>();
  }
  return true;
}

}  // namespace

void MergeExistingBackends(const std::filesystem::path& existingJsonPath, ReflectedShader& out) {
  std::ifstream in(existingJsonPath);
  if (!in) return;
  try {
    nlohmann::json j;
    in >> j;
    if (!j.contains("backends") || !j["backends"].is_object()) return;
    for (auto it = j["backends"].begin(); it != j["backends"].end(); ++it) {
      if (out.backends.contains(it.key())) continue;
      ReflectedBackend preserved{};
      if (TryParsePreservedBackend(it.value(), preserved)) {
        out.backends.emplace(it.key(), std::move(preserved));
      }
    }
  } catch (const std::exception&) {
    return;
  }
}

std::string SerializeShaderJson(const ReflectedShader& shader) {
  nlohmann::json j;
  j["schema_version"] = kShaderJsonSchemaVersion;
  j["name"] = shader.name;
  j["stage"] = "fragment";
  j["source"] = shader.sourcePath;
  j["source_lang"] = shader.sourceLang;
  j["content_hash"] = "sha256:" + shader.contentHash;
  j["resources"] = {
      {"num_samplers", shader.numSamplers},
      {"num_storage_textures", shader.numStorageTextures},
      {"num_storage_buffers", shader.numStorageBuffers},
      {"num_uniform_buffers", shader.numUniformBuffers},
  };

  nlohmann::json samplers = nlohmann::json::array();
  for (const auto& s : shader.samplers) {
    nlohmann::json sj = {
        {"name", s.name}, {"set", s.set}, {"binding", s.binding}, {"role", s.isPrimary ? "primary" : "extra"}};
    if (!s.isPrimary) sj["extra_slot"] = s.extraSlot;
    samplers.push_back(std::move(sj));
  }
  j["samplers"] = std::move(samplers);

  nlohmann::json ubos = nlohmann::json::array();
  for (const auto& u : shader.uniformBuffers) {
    nlohmann::json fields = nlohmann::json::array();
    for (const auto& f : u.fields) {
      fields.push_back({{"name", f.name}, {"type", f.type}, {"offset", f.offset}, {"size", f.size}});
    }
    ubos.push_back({{"name", u.name}, {"set", u.set}, {"binding", u.binding}, {"size", u.size}, {"fields", fields}});
  }
  j["uniform_buffers"] = std::move(ubos);

  nlohmann::json backends = nlohmann::json::object();
  for (const auto& [fmt, b] : shader.backends) {
    backends[fmt] = {{"file", b.file}, {"entrypoint", b.entrypoint}, {"override", b.isOverride}};
  }
  j["backends"] = std::move(backends);
  return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
}

std::string ComputeSha256Hex(const std::vector<std::uint8_t>& data) {
  static constexpr std::array<std::uint32_t, 64> k = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  auto rotr = [](const std::uint32_t x, const std::uint32_t n) { return (x >> n) | (x << (32U - n)); };
  std::array<std::uint32_t, 8> h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

  std::vector<std::uint8_t> msg = data;
  const std::uint64_t bitLen = static_cast<std::uint64_t>(msg.size()) * 8ULL;
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) msg.push_back(0x00U);
  for (int i = 7; i >= 0; --i) msg.push_back(static_cast<std::uint8_t>((bitLen >> (i * 8)) & 0xFFU));

  for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64U) {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16U; ++i) {
      w[i] = (static_cast<std::uint32_t>(msg[chunk + i * 4U]) << 24U) |
             (static_cast<std::uint32_t>(msg[chunk + i * 4U + 1U]) << 16U) |
             (static_cast<std::uint32_t>(msg[chunk + i * 4U + 2U]) << 8U) |
             static_cast<std::uint32_t>(msg[chunk + i * 4U + 3U]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, hh] = h;
    for (std::size_t i = 0; i < 64U; ++i) {
      const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t t1 = hh + s1 + ch + k[i] + w[i];
      const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t t2 = s0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (const std::uint32_t v : h) oss << std::setw(8) << v;
  return oss.str();
}

}  // namespace octarine::shaderc
