// SPDX-FileCopyrightText: 2026 Octarine Club
// SPDX-License-Identifier: MIT
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Reflector.h"

namespace {
constexpr std::size_t kMaxInputBytes = 64U * 1024U;
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, const std::size_t size) {
  if (size < 2U || size > kMaxInputBytes) {
    return 0;
  }

  const std::uint8_t mode = data[0] % 2U;
  const std::uint8_t* payload = data + 1;
  const std::size_t payloadSize = size - 1U;

  std::vector<std::string> errors;
  if (mode == 0U) {
    const std::vector<std::uint8_t> spirv(payload, payload + payloadSize);
    octarine::shaderc::ReflectedShader reflected{};
    reflected.name = "fuzz";
    reflected.sourcePath = "fuzz.slang";
    reflected.sourceLang = "slang";
    if (octarine::shaderc::ReflectAndValidateSpirv(spirv, "fuzz.spv", reflected, errors)) {
      reflected.contentHash = octarine::shaderc::ComputeSha256Hex(spirv);
      const std::string emitted = octarine::shaderc::SerializeShaderJson(reflected);
      std::vector<std::string> jsonErrors;
      (void)octarine::shaderc::ValidateManualShaderJsonString(emitted, "fuzz.shader.json", jsonErrors);
    }
  } else {
    const std::string_view jsonText(reinterpret_cast<const char*>(payload), payloadSize);
    (void)octarine::shaderc::ValidateManualShaderJsonString(jsonText, "fuzz.shader.json", errors);
  }
  return 0;
}
