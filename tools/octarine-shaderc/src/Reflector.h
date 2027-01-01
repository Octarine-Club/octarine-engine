#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace octarine::shaderc {

constexpr std::uint32_t kMaxSamplers = 5;        // 1 primary + 4 extra
constexpr std::uint32_t kMaxUniformBytes = 256;  // Matches MaterialRegistry::kMaxUniformBytes
constexpr int kShaderJsonSchemaVersion = 1;

struct ReflectedField {
  std::string name{};
  std::string type{};  // float, vec2, vec4, int, ivec2, ivec4, uint, uvec2, uvec4, mat4
  std::uint32_t offset = 0;
  std::uint32_t size = 0;
};

struct ReflectedSampler {
  std::string name{};
  std::uint32_t set = 2;
  std::uint32_t binding = 0;
  bool isPrimary = false;
  std::uint32_t extraSlot = 0;
};

struct ReflectedUniformBuffer {
  std::string name{};
  std::uint32_t set = 3;
  std::uint32_t binding = 0;
  std::uint32_t size = 0;
  std::vector<ReflectedField> fields{};
};

struct ReflectedBackend {
  std::string file{};
  std::string entrypoint{};
  bool isOverride = false;
};

struct ReflectedShader {
  std::string name{};
  std::string sourcePath{};
  std::string sourceLang{};
  std::string contentHash{};
  std::uint32_t numSamplers = 0;
  std::uint32_t numStorageTextures = 0;
  std::uint32_t numStorageBuffers = 0;
  std::uint32_t numUniformBuffers = 0;
  std::vector<ReflectedSampler> samplers{};
  std::vector<ReflectedUniformBuffer> uniformBuffers{};
  std::map<std::string, ReflectedBackend> backends{};
};

[[nodiscard]] bool ReflectAndValidateSpirv(const std::vector<std::uint8_t>& spirvBytes,
                                           const std::string& diagnosticLabel, ReflectedShader& out,
                                           std::vector<std::string>& errors);

[[nodiscard]] bool ValidateManualShaderJsonString(std::string_view jsonText, const std::string& label,
                                                  std::vector<std::string>& errors);

[[nodiscard]] bool ValidateManualShaderJson(const std::filesystem::path& jsonPath, std::vector<std::string>& errors);

void MergeExistingBackends(const std::filesystem::path& existingJsonPath, ReflectedShader& out);

[[nodiscard]] std::string SerializeShaderJson(const ReflectedShader& shader);

[[nodiscard]] std::string ComputeSha256Hex(const std::vector<std::uint8_t>& data);

}  // namespace octarine::shaderc
