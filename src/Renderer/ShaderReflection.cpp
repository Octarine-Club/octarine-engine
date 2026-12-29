#include "Renderer/ShaderReflection.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>

namespace {

// Reads an integer JSON property as uint32_t without triggering double-to-unsigned UB
// when a malformed JSON document supplies a float, negative, out-of-range, or non-numeric value.
// Missing keys use `fallback`; present keys with invalid types/ranges return false so the caller
// rejects the malformed reflection document cleanly.
bool ReadUint32Field(const nlohmann::json& obj, const char* key, const std::uint32_t fallback,
                     std::uint32_t& out) noexcept {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    out = fallback;
    return true;
  }
  if (it->is_number_unsigned()) {
    const auto v = it->get<std::uint64_t>();
    if (v <= std::numeric_limits<std::uint32_t>::max()) {
      out = static_cast<std::uint32_t>(v);
      return true;
    }
    return false;
  }
  if (it->is_number_integer()) {
    const auto v = it->get<std::int64_t>();
    if (v >= 0 && v <= static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
      out = static_cast<std::uint32_t>(v);
      return true;
    }
    return false;
  }
  return false;
}

bool ParseUniformTypeToken(const std::string_view token, ShaderUniformType& out) noexcept {
  if (token == "float") {
    out = ShaderUniformType::Float;
    return true;
  }
  if (token == "vec2") {
    out = ShaderUniformType::Vec2;
    return true;
  }
  if (token == "vec4") {
    out = ShaderUniformType::Vec4;
    return true;
  }
  if (token == "int") {
    out = ShaderUniformType::Int;
    return true;
  }
  if (token == "ivec2") {
    out = ShaderUniformType::IVec2;
    return true;
  }
  if (token == "ivec4") {
    out = ShaderUniformType::IVec4;
    return true;
  }
  if (token == "uint") {
    out = ShaderUniformType::Uint;
    return true;
  }
  if (token == "uvec2") {
    out = ShaderUniformType::UVec2;
    return true;
  }
  if (token == "uvec4") {
    out = ShaderUniformType::UVec4;
    return true;
  }
  if (token == "mat4") {
    out = ShaderUniformType::Mat4;
    return true;
  }
  return false;
}

bool ParseSamplersArray(const nlohmann::json& arr, ShaderReflection& out) {
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    ShaderSamplerDesc desc{};
    desc.name = item.value("name", "");
    if (!ReadUint32Field(item, "binding", 0U, desc.binding)) return false;
    desc.isPrimary = item.value("role", "") == "primary" || desc.binding == 0U;
    if (!ReadUint32Field(item, "extra_slot", desc.isPrimary ? 0U : (desc.binding - 1U), desc.extraSlot)) return false;
    out.samplers.push_back(std::move(desc));
  }
  return true;
}

bool ParseUniformFields(const nlohmann::json& fieldsArr, ShaderReflection& out) {
  for (const auto& f : fieldsArr) {
    if (!f.is_object()) continue;
    ShaderUniformType ut{};
    if (!ParseUniformTypeToken(f.value("type", ""), ut)) continue;
    ShaderUniformField field{};
    field.name = f.value("name", "");
    if (!ReadUint32Field(f, "offset", 0U, field.offset)) return false;
    if (!ReadUint32Field(f, "size", 0U, field.size)) return false;
    field.type = ut;
    if (!field.name.empty() && field.size > 0U) {
      out.fields.push_back(std::move(field));
    }
  }
  return true;
}

bool ParseUniformBuffersArray(const nlohmann::json& arr, ShaderReflection& out) {
  for (const auto& ubo : arr) {
    if (!ubo.is_object()) continue;
    std::uint32_t binding = 0U;
    if (!ReadUint32Field(ubo, "binding", 0U, binding)) return false;
    if (binding != 0U) continue;
    if (!ReadUint32Field(ubo, "size", 0U, out.uniformBlockSize)) return false;
    if (ubo.contains("fields") && ubo["fields"].is_array()) {
      if (!ParseUniformFields(ubo["fields"], out)) return false;
    }
    break;
  }
  return true;
}

bool ParseResourcesObject(const nlohmann::json& obj, ShaderReflection& out) {
  return ReadUint32Field(obj, "num_samplers", 1U, out.numSamplers) &&
         ReadUint32Field(obj, "num_storage_textures", 0U, out.numStorageTextures) &&
         ReadUint32Field(obj, "num_storage_buffers", 0U, out.numStorageBuffers) &&
         ReadUint32Field(obj, "num_uniform_buffers", 0U, out.numUniformBuffers);
}

void ParseBackendsObject(const nlohmann::json& obj, ShaderReflection& out) {
  for (const auto& [fmt, bj] : obj.items()) {
    if (!bj.is_object()) continue;
    ShaderBackendDesc desc{};
    desc.format = fmt;
    desc.file = bj.value("file", "");
    desc.entrypoint = bj.value("entrypoint", "");
    desc.isOverride = bj.value("override", false);
    out.backends.push_back(std::move(desc));
  }
}

bool FailReflection(std::string* outError, const char* message) {
  if (outError != nullptr) *outError = message;
  return false;
}

bool ParseReflectionSections(const nlohmann::json& j, ShaderReflection& parsed, std::string* outError) {
  if (j.contains("resources") && j["resources"].is_object() && !ParseResourcesObject(j["resources"], parsed)) {
    return FailReflection(outError, "invalid uint32 field in resources");
  }
  if (j.contains("samplers") && j["samplers"].is_array() && !ParseSamplersArray(j["samplers"], parsed)) {
    return FailReflection(outError, "invalid uint32 field in samplers");
  }
  if (j.contains("uniform_buffers") && j["uniform_buffers"].is_array() &&
      !ParseUniformBuffersArray(j["uniform_buffers"], parsed)) {
    return FailReflection(outError, "invalid uint32 field in uniform_buffers");
  }
  if (j.contains("backends") && j["backends"].is_object()) {
    ParseBackendsObject(j["backends"], parsed);
  }
  return true;
}

bool PopulateShaderReflection(const nlohmann::json& j, ShaderReflection& out, std::string* outError) {
  const auto versionIt = j.find("schema_version");
  if (versionIt == j.end() || !versionIt->is_number_integer() || versionIt->get<std::int64_t>() != 1) {
    return FailReflection(outError, "unsupported schema_version (expected 1)");
  }

  ShaderReflection parsed{};
  parsed.name = j.value("name", "");
  parsed.sourcePath = j.value("source", "");
  parsed.sourceLang = j.value("source_lang", "");
  if (!ParseReflectionSections(j, parsed, outError)) {
    return false;
  }
  out = std::move(parsed);
  return true;
}

}  // namespace

const ShaderUniformField* ShaderReflection::FindField(const std::string_view fieldName) const noexcept {
  for (const auto& f : fields) {
    if (f.name == fieldName) return &f;
  }
  return nullptr;
}

const ShaderSamplerDesc* ShaderReflection::FindExtraSampler(const std::string_view samplerName) const noexcept {
  for (const auto& s : samplers) {
    if (!s.isPrimary && s.name == samplerName) return &s;
  }
  return nullptr;
}

const ShaderBackendDesc* ShaderReflection::FindBackend(const std::string_view fmt) const noexcept {
  for (const auto& b : backends) {
    if (b.format == fmt) return &b;
  }
  return nullptr;
}

const char* ShaderUniformTypeName(const ShaderUniformType type) noexcept {
  switch (type) {
    case ShaderUniformType::Float:
      return "float";
    case ShaderUniformType::Vec2:
      return "vec2";
    case ShaderUniformType::Vec4:
      return "vec4";
    case ShaderUniformType::Int:
      return "int";
    case ShaderUniformType::IVec2:
      return "ivec2";
    case ShaderUniformType::IVec4:
      return "ivec4";
    case ShaderUniformType::Uint:
      return "uint";
    case ShaderUniformType::UVec2:
      return "uvec2";
    case ShaderUniformType::UVec4:
      return "uvec4";
    case ShaderUniformType::Mat4:
      return "mat4";
  }
  return "unknown";
}

bool ParseShaderReflectionJson(const std::string_view jsonText, ShaderReflection& out, std::string* outError) {
  nlohmann::json j = nlohmann::json::parse(jsonText.begin(), jsonText.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    if (outError != nullptr) *outError = "invalid JSON object";
    return false;
  }
  try {
    return PopulateShaderReflection(j, out, outError);
  } catch (const nlohmann::json::exception& e) {
    if (outError != nullptr) *outError = e.what();
    return false;
  }
}
