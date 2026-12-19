#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

#include "Compiler.h"

namespace {

void PrintUsage() {
  std::cout << "Usage: octarine-shaderc [options] <input>\n"
            << "Options:\n"
            << "  --out-dir <dir>     Output directory for compiled binaries and .shader.json\n"
            << "  --name <stem>       Logical shader name (defaults to input stem)\n"
            << "  --targets <list>    Comma-separated: spv,msl,dxil,wgsl (default: spv,msl,dxil)\n"
            << "  -I <dir>            Include / module search path (repeatable)\n"
            << "  --depfile <path>    Emit Makefile-style dependency file\n"
            << "  --source-root <dir> Store 'source' in .shader.json relative to <dir>\n"
            << "  --merge-backends    Preserve existing backend entries in .shader.json\n"
            << "  --in-place          Emit outputs beside input file\n"
            << "  --validate-meta     Validate a standalone manual .shader.json without SPIR-V\n"
            << "  --tool-dir <dir>    Extra directory searched first for slangc/glslc/dxc/shadercross\n"
            << "  --skip-validate     Skip spirv-val (still runs SPIRV-Reflect ABI checks)\n"
            << "  --help              Print this help message\n";
}

std::vector<std::string> SplitCsv(const std::string& raw) {
  std::vector<std::string> items;
  std::stringstream ss(raw);
  std::string part;
  while (std::getline(ss, part, ',')) {
    if (!part.empty()) items.push_back(part);
  }
  return items;
}

std::optional<std::filesystem::path> ResolveSelfExecutablePath(const char* argv0) {
  std::error_code ec;
#if defined(__APPLE__)
  uint32_t bufSize = 0;
  _NSGetExecutablePath(nullptr, &bufSize);
  if (bufSize > 0U) {
    std::string buf(bufSize, '\0');
    if (_NSGetExecutablePath(buf.data(), &bufSize) == 0) {
      return std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
    }
  }
#elif defined(_WIN32)
  std::wstring buf(MAX_PATH, L'\0');
  const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (len > 0U && len < buf.size()) {
    buf.resize(len);
    return std::filesystem::weakly_canonical(std::filesystem::path(buf), ec);
  }
#elif defined(__linux__)
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !exe.empty()) return std::filesystem::weakly_canonical(exe, ec);
#endif
  if (argv0 != nullptr) {
    const std::filesystem::path raw(argv0);
    if (raw.has_parent_path()) {
      return std::filesystem::weakly_canonical(raw, ec);
    }
  }
  return std::nullopt;
}

bool TryApplyBoolFlag(const std::string& arg, octarine::shaderc::CompileOptions& opts) {
  if (arg == "--in-place") {
    opts.inPlace = true;
    return true;
  }
  if (arg == "--merge-backends") {
    opts.mergeBackends = true;
    return true;
  }
  if (arg == "--validate-meta") {
    opts.validateMetaOnly = true;
    return true;
  }
  if (arg == "--skip-validate") {
    opts.skipValidate = true;
    return true;
  }
  return false;
}

bool TryApplyValueFlag(const std::string& arg, const char* value, octarine::shaderc::CompileOptions& opts) {
  if (arg == "--out-dir") {
    opts.outDir = value;
  } else if (arg == "--source-root") {
    opts.sourceRoot = value;
  } else if (arg == "--name") {
    opts.shaderName = value;
  } else if (arg == "--targets") {
    opts.targets = SplitCsv(value);
  } else if (arg == "-I") {
    opts.includeDirs.emplace_back(value);
  } else if (arg == "--depfile") {
    opts.depfilePath = value;
  } else if (arg == "--tool-dir") {
    opts.toolDirs.emplace_back(value);
  } else {
    return false;
  }
  return true;
}

bool IsValueFlag(const std::string& arg) {
  return arg == "--out-dir" || arg == "--source-root" || arg == "--name" || arg == "--targets" || arg == "-I" ||
         arg == "--depfile" || arg == "--tool-dir";
}

// Returns std::nullopt to continue execution, or an immediate exit code (0 for --help, 2 on error).
std::optional<int> ParseCliArgs(int argc, char** argv, octarine::shaderc::CompileOptions& opts) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return 0;
    }
    if (TryApplyBoolFlag(arg, opts)) continue;
    if (IsValueFlag(arg)) {
      if (i + 1 >= argc) {
        std::cerr << "error: missing argument for " << arg << "\n";
        return 2;
      }
      TryApplyValueFlag(arg, argv[++i], opts);
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      std::cerr << "error: unknown option '" << arg << "'\n";
      return 2;
    }
    opts.inputPath = arg;
  }
  if (opts.inputPath.empty()) {
    PrintUsage();
    return 2;
  }
  return std::nullopt;
}

void AppendBundledShaderLibs(const std::filesystem::path& selfDir, std::vector<std::filesystem::path>& includeDirs) {
  std::error_code ec;
  std::unordered_set<std::string> seen;
  for (const auto& existing : includeDirs) {
    const auto canon = std::filesystem::weakly_canonical(existing, ec);
    seen.insert(ec ? existing.generic_string() : canon.generic_string());
  }
  const auto binParent = selfDir.parent_path();
  const std::filesystem::path bundledCandidates[] = {
      binParent / "share" / "octarine" / "shaders" / "lib",
      binParent / "shaders" / "lib",
  };
  for (const auto& cand : bundledCandidates) {
    if (!std::filesystem::is_directory(cand, ec)) continue;
    const auto canon = std::filesystem::weakly_canonical(cand, ec);
    const std::string key = ec ? cand.generic_string() : canon.generic_string();
    if (seen.insert(key).second) {
      includeDirs.push_back(ec ? cand : canon);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  octarine::shaderc::CompileOptions opts{};
  std::optional<std::filesystem::path> selfDir;
  if (const auto selfExe = ResolveSelfExecutablePath(argc > 0 ? argv[0] : nullptr);
      selfExe.has_value() && selfExe->has_parent_path()) {
    selfDir = selfExe->parent_path();
    opts.toolDirs.push_back(*selfDir);
  }
  if (const auto earlyExit = ParseCliArgs(argc, argv, opts); earlyExit.has_value()) {
    return *earlyExit;
  }
  if (selfDir.has_value()) {
    AppendBundledShaderLibs(*selfDir, opts.includeDirs);
  }

  std::vector<std::string> errors;
  const int rc = octarine::shaderc::CompileShader(opts, errors);
  for (const auto& err : errors) {
    std::cerr << "error: " << err << "\n";
  }
  return rc;
}
