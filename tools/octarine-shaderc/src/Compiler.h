#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace octarine::shaderc {

struct CompileOptions {
  std::filesystem::path inputPath{};
  std::filesystem::path outDir{};
  std::filesystem::path depfilePath{};
  std::filesystem::path sourceRoot{};
  std::string shaderName{};
  std::vector<std::string> targets{"spv", "msl", "dxil"};
  std::vector<std::filesystem::path> includeDirs{};
  std::vector<std::filesystem::path> toolDirs{};
  bool inPlace = false;
  bool mergeBackends = false;
  bool validateMetaOnly = false;
  bool skipValidate = false;
};

[[nodiscard]] int CompileShader(const CompileOptions& opts, std::vector<std::string>& errors);

}  // namespace octarine::shaderc
