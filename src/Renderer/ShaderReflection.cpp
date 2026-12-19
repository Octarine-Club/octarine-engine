#include "Renderer/ShaderReflection.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace {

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

void ParseSamplersArray(const nlohmann::json& arr, ShaderReflection& out) {
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    ShaderSamplerDesc desc{};
    desc.name = item.value("name", "");
    desc.binding = item.value("binding", 0U);
    desc.isPrimary = item.value("role", "") == "primary" || desc.binding == 0U;
    desc.extraSlot = item.value("extra_slot", desc.isPrimary ? 0U : (desc.binding - 1U));
    out.samplers.push_back(std::move(desc));
  }
}

void ParseUniformFields(const nlohmann::json& fieldsArr, ShaderReflection& out) {
  for (const auto& f : fieldsArr) {
    if (!f.is_object()) continue;
    ShaderUniformType ut{};
    if (!ParseUniformTypeToken(f.value("type", ""), ut)) continue;
    ShaderUniformField field{};
    field.name = f.value("name", "");
    field.offset = f.value("offset", 0U);
    field.size = f.value("size", 0U);
    field.type = ut;
    if (!field.name.empty() && field.size > 0U) {
      out.fields.push_back(std::move(field));
    }
  }
}

void ParseUniformBuffersArray(const nlohmann::json& arr, ShaderReflection& out) {
  for (const auto& ubo : arr) {
    if (!ubo.is_object() || ubo.value("binding", 0U) != 0U) continue;
    out.uniformBlockSize = ubo.value("size", 0U);
    if (ubo.contains("fields") && ubo["fields"].is_array()) {
      ParseUniformFields(ubo["fields"], out);
    }
    break;
  }
}

void ParseResourcesObject(const nlohmann::json& obj, ShaderReflection& out) {
  out.numSamplers = obj.value("num_samplers", 1U);
  out.numStorageTextures = obj.value("num_storage_textures", 0U);
  out.numStorageBuffers = obj.value("num_storage_buffers", 0U);
  out.numUniformBuffers = obj.value("num_uniform_buffers", 0U);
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

bool PopulateShaderReflection(const nlohmann::json& j, ShaderReflection& out, std::string* outError) {
  if (!j.contains("schema_version") || !j["schema_version"].is_number_integer() ||
      j["schema_version"].get<int>() != 1) {
    if (outError != nullptr) *outError = "unsupported schema_version (expected 1)";
    return false;
  }

  ShaderReflection parsed{};
  parsed.name = j.value("name", "");
  parsed.sourcePath = j.value("source", "");
  parsed.sourceLang = j.value("source_lang", "");
  if (j.contains("resources") && j["resources"].is_object()) {
    ParseResourcesObject(j["resources"], parsed);
  }
  if (j.contains("samplers") && j["samplers"].is_array()) {
    ParseSamplersArray(j["samplers"], parsed);
  }
  if (j.contains("uniform_buffers") && j["uniform_buffers"].is_array()) {
    ParseUniformBuffersArray(j["uniform_buffers"], parsed);
  }
  if (j.contains("backends") && j["backends"].is_object()) {
    ParseBackendsObject(j["backends"], parsed);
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
