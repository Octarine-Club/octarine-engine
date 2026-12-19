#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

enum class ShaderUniformType : std::uint8_t {
  Float = 0,
  Vec2,
  Vec4,
  Int,
  IVec2,
  IVec4,
  Uint,
  UVec2,
  UVec4,
  Mat4,
};

struct ShaderUniformField {
  std::string name{};
  std::uint32_t offset = 0;
  std::uint32_t size = 0;
  ShaderUniformType type = ShaderUniformType::Float;
};

struct ShaderSamplerDesc {
  std::string name{};
  std::uint32_t binding = 0;
  std::uint32_t extraSlot = 0;
  bool isPrimary = false;
};

struct ShaderBackendDesc {
  std::string format{};      // "spv", "msl", "metallib", "dxil", "wgsl"
  std::string file{};        // Companion filename relative to shader directory
  std::string entrypoint{};  // "main" or "main0"
  bool isOverride = false;
};

struct ShaderReflection {
  std::string name{};
  std::string sourcePath{};
  std::string sourceLang{};
  std::uint32_t numSamplers = 1;
  std::uint32_t numStorageTextures = 0;
  std::uint32_t numStorageBuffers = 0;
  std::uint32_t numUniformBuffers = 0;
  std::uint32_t uniformBlockSize = 0;  // Slot 0 UBO size in bytes (multiple of 16)
  std::vector<ShaderUniformField> fields{};
  std::vector<ShaderSamplerDesc> samplers{};
  std::vector<ShaderBackendDesc> backends{};

  // Linear scans avoid constructing temporary std::string keys from std::string_view and are
  // faster than hashing for typical fragment shaders (<= 16 fields / <= 5 samplers).
  [[nodiscard]] const ShaderUniformField* FindField(std::string_view fieldName) const noexcept;
  [[nodiscard]] const ShaderSamplerDesc* FindExtraSampler(std::string_view samplerName) const noexcept;
  [[nodiscard]] const ShaderBackendDesc* FindBackend(std::string_view fmt) const noexcept;
};

[[nodiscard]] const char* ShaderUniformTypeName(ShaderUniformType type) noexcept;

[[nodiscard]] bool ParseShaderReflectionJson(std::string_view jsonText, ShaderReflection& out,
                                             std::string* outError = nullptr);
