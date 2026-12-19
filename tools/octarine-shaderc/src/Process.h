#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace octarine::shaderc {

struct ProcessResult {
  int exitCode = -1;
  std::string stdoutText{};
  std::string stderrText{};
};

// Locate an external CLI executable across extraDirs, OCTARINE_SHADER_TOOLS_DIR, VULKAN_SDK/bin, and PATH.
[[nodiscard]] std::optional<std::filesystem::path> FindToolExecutable(
    const std::string& name, const std::vector<std::filesystem::path>& extraDirs);

// Invoke a subprocess directly via argument array (no shell interpolation).
[[nodiscard]] ProcessResult RunProcess(const std::vector<std::string>& args);

}  // namespace octarine::shaderc
