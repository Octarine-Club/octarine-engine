#include "Compiler.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <optional>
#include <ranges>
#include <sstream>
#include <unordered_set>

#include "Process.h"
#include "Reflector.h"

namespace octarine::shaderc {
namespace {

std::string DeriveShaderStem(const std::filesystem::path& input) {
  std::string name = input.filename().string();
  for (const char* suffix :
       {".frag.glsl", ".frag.slang", ".frag.hlsl", ".shader.json", ".slang", ".glsl", ".frag", ".hlsl", ".spv"}) {
    const std::string_view sv(suffix);
    if (name.size() > sv.size() && name.ends_with(sv)) {
      name.resize(name.size() - sv.size());
      break;
    }
  }
  return name;
}

std::string DetectSourceLang(const std::filesystem::path& input) {
  const std::string fn = input.filename().string();
  if (fn.ends_with(".slang")) return "slang";
  if (fn.ends_with(".glsl") || fn.ends_with(".frag")) return "glsl";
  if (fn.ends_with(".hlsl")) return "hlsl";
  if (fn.ends_with(".spv")) return "spirv";
  return "";
}

std::optional<std::vector<std::uint8_t>> ReadBinaryFile(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary | std::ios::ate);
  if (!in) return std::nullopt;
  const auto sz = in.tellg();
  if (sz < 0) return std::nullopt;
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
  in.seekg(0, std::ios::beg);
  if (!buf.empty() && !in.read(reinterpret_cast<char*>(buf.data()), sz)) return std::nullopt;
  return buf;
}

bool WriteTextFile(const std::filesystem::path& p, const std::string& content) {
  std::error_code ec;
  if (p.has_parent_path()) {
    std::filesystem::create_directories(p.parent_path(), ec);
  }
  std::ofstream out(p, std::ios::binary);
  if (!out) return false;
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  return out.good();
}

bool IsHlslHeaderFile(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext == ".hlsl" || ext == ".hlsli" || ext == ".h";
}

std::vector<std::filesystem::path> DeduplicateIncludeDirs(const std::vector<std::filesystem::path>& includeDirs) {
  std::vector<std::filesystem::path> valid;
  std::unordered_set<std::string> seen;
  std::error_code ec;
  for (const auto& inc : includeDirs) {
    if (!std::filesystem::is_directory(inc, ec)) continue;
    const auto canon = std::filesystem::weakly_canonical(inc, ec);
    const std::string key = ec ? inc.generic_string() : canon.generic_string();
    if (seen.insert(key).second) {
      valid.push_back(ec ? inc : canon);
    }
  }
  return valid;
}

std::filesystem::path MakeUniqueHlslStageDir(const std::string& stem) {
  static std::atomic<std::uint64_t> counter{0};
  std::error_code ec;
  const auto tempRoot = std::filesystem::temp_directory_path(ec);
  if (ec || tempRoot.empty()) return {};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto seq = counter.fetch_add(1U, std::memory_order_relaxed);
  return tempRoot / ("oct_hlsl_inc_" + stem + "_" + std::to_string(stamp) + "_" + std::to_string(seq));
}

bool CopyHlslHeadersFromDir(const std::filesystem::path& srcDir, const std::filesystem::path& dstDir,
                            std::vector<std::string>& errors) {
  std::error_code ec;
  auto it = std::filesystem::recursive_directory_iterator(srcDir, ec);
  if (ec) {
    errors.push_back("Failed to scan HLSL include dir '" + srcDir.string() + "': " + ec.message());
    return false;
  }
  for (; it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      errors.push_back("Failed while scanning HLSL include dir '" + srcDir.string() + "': " + ec.message());
      return false;
    }
    if (!it->is_regular_file(ec) || !IsHlslHeaderFile(it->path())) continue;
    const auto rel = std::filesystem::relative(it->path(), srcDir, ec);
    if (ec || rel.empty()) continue;
    const auto dst = dstDir / rel;
    std::filesystem::create_directories(dst.parent_path(), ec);
    std::filesystem::copy_file(it->path(), dst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      errors.push_back("Failed to stage HLSL include '" + it->path().string() + "': " + ec.message());
      return false;
    }
  }
  return true;
}

// shadercross rejects repeated '-I' flags; merge multiple include roots into one temporary folder
// outside outDir in reverse-priority order so earlier include directories take precedence.
bool StageHlslIncludeDir(const std::vector<std::filesystem::path>& includeDirs, const std::filesystem::path& tempDir,
                         std::vector<std::string>& errors) {
  if (tempDir.empty()) {
    errors.emplace_back("Failed to resolve system temp directory for HLSL include staging.");
    return false;
  }
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  if (ec) {
    errors.push_back("Failed to create HLSL include stage dir '" + tempDir.string() + "': " + ec.message());
    return false;
  }
  for (const auto& dir : std::views::reverse(includeDirs)) {
    if (!CopyHlslHeadersFromDir(dir, tempDir, errors)) return false;
  }
  return true;
}

std::string FormatPortableSourcePath(const std::filesystem::path& inputPath, const std::filesystem::path& sourceRoot) {
  if (!sourceRoot.empty()) {
    std::error_code ec;
    const auto canonInput = std::filesystem::weakly_canonical(inputPath, ec);
    const auto canonRoot = std::filesystem::weakly_canonical(sourceRoot, ec);
    if (!ec) {
      const auto rel = std::filesystem::relative(canonInput, canonRoot, ec);
      if (!ec && !rel.empty()) {
        const std::string generic = rel.generic_string();
        if (generic != ".." && !generic.starts_with("../")) {
          return generic;
        }
      }
    }
  }
  return inputPath.generic_string();
}

void AppendIncludeFlags(const std::vector<std::filesystem::path>& includeDirs, std::vector<std::string>& args) {
  for (const auto& inc : includeDirs) {
    args.emplace_back("-I");
    args.push_back(inc.string());
  }
}

bool BuildSlangArgs(const CompileOptions& opts, const std::filesystem::path& spvOut,
                    const std::filesystem::path& depTmp, std::vector<std::string>& args,
                    std::vector<std::string>& errors) {
  auto exe = FindToolExecutable("slangc", opts.toolDirs);
  if (!exe) {
    errors.emplace_back("Missing 'slangc' on PATH / OCTARINE_SHADER_TOOLS_DIR / VULKAN_SDK.");
    return false;
  }
  args = {exe->string(), "-target",  "spirv",  "-profile", "spirv_1_0",
          "-stage",      "fragment", "-entry", "main",     "-fvk-use-entrypoint-name"};
  AppendIncludeFlags(opts.includeDirs, args);
  if (!depTmp.empty()) {
    args.emplace_back("-depfile");
    args.push_back(depTmp.string());
  }
  args.emplace_back("-o");
  args.push_back(spvOut.string());
  args.push_back(opts.inputPath.string());
  return true;
}

bool BuildGlslArgs(const CompileOptions& opts, const std::filesystem::path& spvOut, const std::filesystem::path& depTmp,
                   std::vector<std::string>& args, std::vector<std::string>& errors) {
  auto exe = FindToolExecutable("glslc", opts.toolDirs);
  if (!exe) {
    errors.emplace_back("Missing 'glslc' on PATH / OCTARINE_SHADER_TOOLS_DIR / VULKAN_SDK.");
    return false;
  }
  args = {exe->string(), "--target-env=vulkan1.0", "-fshader-stage=frag", "-O", "-g"};
  AppendIncludeFlags(opts.includeDirs, args);
  if (!depTmp.empty()) {
    args.emplace_back("-MD");
    args.emplace_back("-MF");
    args.push_back(depTmp.string());
  }
  args.push_back(opts.inputPath.string());
  args.emplace_back("-o");
  args.push_back(spvOut.string());
  return true;
}

bool BuildHlslShadercrossArgs(const std::filesystem::path& xcPath, const CompileOptions& opts, const std::string& stem,
                              const std::filesystem::path& spvOut, std::vector<std::string>& args,
                              std::filesystem::path& stagedHlslInc, std::vector<std::string>& errors) {
  args = {xcPath.string(), opts.inputPath.string(), "-s", "HLSL", "-d", "SPIRV", "-t", "fragment", "-e", "main"};
  const auto validIncs = DeduplicateIncludeDirs(opts.includeDirs);
  if (validIncs.size() == 1U) {
    args.emplace_back("-I");
    args.push_back(validIncs.front().string());
  } else if (validIncs.size() > 1U) {
    stagedHlslInc = MakeUniqueHlslStageDir(stem);
    if (!StageHlslIncludeDir(validIncs, stagedHlslInc, errors)) {
      return false;
    }
    args.emplace_back("-I");
    args.push_back(stagedHlslInc.string());
  }
  args.emplace_back("-o");
  args.push_back(spvOut.string());
  return true;
}

bool BuildHlslArgs(const CompileOptions& opts, const std::string& stem, const std::filesystem::path& spvOut,
                   std::vector<std::string>& args, std::filesystem::path& stagedHlslInc,
                   std::vector<std::string>& errors) {
  if (auto xc = FindToolExecutable("shadercross", opts.toolDirs)) {
    return BuildHlslShadercrossArgs(*xc, opts, stem, spvOut, args, stagedHlslInc, errors);
  }
  if (auto dxc = FindToolExecutable("dxc", opts.toolDirs)) {
    args = {dxc->string(), "-T", "ps_6_0", "-E", "main", "-spirv", "-fspv-target-env=vulkan1.0", "-fvk-use-gl-layout"};
    AppendIncludeFlags(DeduplicateIncludeDirs(opts.includeDirs), args);
    args.emplace_back("-Fo");
    args.push_back(spvOut.string());
    args.push_back(opts.inputPath.string());
    return true;
  }
  errors.emplace_back("Missing 'shadercross' or 'dxc' for HLSL compilation.");
  return false;
}

bool CompileFrontendToSpirv(const CompileOptions& opts, const std::string& lang, const std::string& stem,
                            const std::filesystem::path& spvOut, const std::filesystem::path& depTmp,
                            std::vector<std::string>& errors) {
  if (lang == "spirv") {
    std::error_code ec;
    std::filesystem::copy_file(opts.inputPath, spvOut, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) errors.push_back("Failed to copy SPIR-V input: " + ec.message());
    return !ec;
  }

  std::vector<std::string> args;
  std::filesystem::path stagedHlslInc;
  bool built = false;
  if (lang == "slang") {
    built = BuildSlangArgs(opts, spvOut, depTmp, args, errors);
  } else if (lang == "glsl") {
    built = BuildGlslArgs(opts, spvOut, depTmp, args, errors);
  } else if (lang == "hlsl") {
    built = BuildHlslArgs(opts, stem, spvOut, args, stagedHlslInc, errors);
  } else {
    errors.push_back(opts.inputPath.string() + ": unsupported shader extension.");
    return false;
  }

  auto cleanupStageDir = [&]() {
    if (!stagedHlslInc.empty()) {
      std::error_code rmEc;
      std::filesystem::remove_all(stagedHlslInc, rmEc);
    }
  };
  if (!built) {
    cleanupStageDir();
    return false;
  }

  const auto res = RunProcess(args);
  cleanupStageDir();
  if (res.exitCode != 0) {
    const std::string msg = !res.stderrText.empty() ? res.stderrText : res.stdoutText;
    errors.push_back("Frontend compile failed (" + lang + "):\n" + msg);
    return false;
  }
  return true;
}

bool ValidateWithSpirvVal(const CompileOptions& opts, const std::filesystem::path& spvPath,
                          std::vector<std::string>& errors) {
  if (opts.skipValidate) return true;
  auto exe = FindToolExecutable("spirv-val", opts.toolDirs);
  if (!exe) return true;  // Optional when spirv-val is not installed; SPIRV-Reflect still runs.
  const auto res = RunProcess({exe->string(), spvPath.string()});
  if (res.exitCode != 0) {
    errors.push_back("spirv-val failed:\n" + (!res.stderrText.empty() ? res.stderrText : res.stdoutText));
    return false;
  }
  return true;
}

std::string ResolveBackendDestFlag(const std::string& target) {
  if (target == "msl") return "MSL";
  if (target == "dxil") return "DXIL";
  if (target == "wgsl") return "WGSL";
  return {};
}

bool CopyBackendFile(const std::filesystem::path& src, const std::filesystem::path& dst, const char* label,
                     std::vector<std::string>& errors) {
  std::error_code ec;
  std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    errors.push_back(std::string("Failed to ") + label + " '" + dst.string() + "': " + ec.message());
    return false;
  }
  return true;
}

bool EmitBackendTarget(const CompileOptions& opts, const std::string& stem, const std::string& target,
                       const std::filesystem::path& spvPath, const std::filesystem::path& outDir,
                       ReflectedBackend& outBackend, std::vector<std::filesystem::path>& extraDeps,
                       std::vector<std::string>& errors) {
  const std::string outFileName = stem + ".frag." + target;
  const std::filesystem::path outFile = outDir / outFileName;
  const std::filesystem::path overridePath = opts.inputPath.parent_path() / (stem + ".override." + target);

  outBackend.file = outFileName;
  outBackend.entrypoint = (target == "msl" || target == "metallib") ? "main0" : "main";
  outBackend.isOverride = false;

  std::error_code ec;
  if (std::filesystem::is_regular_file(overridePath, ec)) {
    if (!CopyBackendFile(overridePath, outFile, "copy override to", errors)) return false;
    outBackend.isOverride = true;
    extraDeps.push_back(overridePath);
    return true;
  }

  if (target == "spv") {
    return spvPath == outFile || CopyBackendFile(spvPath, outFile, "write", errors);
  }

  const std::string destFlag = ResolveBackendDestFlag(target);
  if (destFlag.empty()) {
    errors.push_back("Unsupported backend target '" + target + "' (expected spv, msl, dxil, wgsl).");
    return false;
  }

  auto xc = FindToolExecutable("shadercross", opts.toolDirs);
  if (!xc) {
    errors.push_back("Missing prebuilt 'shadercross' CLI for target '" + target + "'.");
    return false;
  }
  const auto res = RunProcess({xc->string(), spvPath.string(), "-s", "SPIRV", "-d", destFlag, "-t", "fragment", "-e",
                               "main", "-o", outFile.string()});
  if (res.exitCode != 0) {
    errors.push_back("shadercross (" + target + ") failed:\n" +
                     (!res.stderrText.empty() ? res.stderrText : res.stdoutText));
    return false;
  }
  return true;
}

bool EmitAllBackends(const CompileOptions& opts, const std::string& stem, const std::filesystem::path& tmpSpv,
                     const std::filesystem::path& outDir, ReflectedShader& reflected,
                     std::vector<std::filesystem::path>& extraDeps, std::vector<std::string>& errors) {
  for (const auto& target : opts.targets) {
    ReflectedBackend backend{};
    if (!EmitBackendTarget(opts, stem, target, tmpSpv, outDir, backend, extraDeps, errors)) {
      return false;
    }
    reflected.backends[target] = std::move(backend);
  }
  return true;
}

void PrepareDepfilePath(const std::filesystem::path& depfilePath) {
  if (depfilePath.empty()) return;
  std::error_code ec;
  if (depfilePath.has_parent_path()) {
    std::filesystem::create_directories(depfilePath.parent_path(), ec);
  }
  // Clear any stale depfile from prior runs so frontends that do not emit a depfile (e.g. HLSL)
  // never inherit or duplicate old override dependencies.
  std::filesystem::remove(depfilePath, ec);
}

std::size_t FindDepfileRuleColon(const std::string_view text) noexcept {
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\\' && i + 1 < text.size()) {
      ++i;
      continue;
    }
    if (text[i] == ':') {
      const bool nextIsSep = (i + 1 == text.size()) || text[i + 1] == ' ' || text[i + 1] == '\t' ||
                             text[i + 1] == '\r' || text[i + 1] == '\n';
      if (nextIsSep) return i;
    }
  }
  return std::string_view::npos;
}

void FinalizeDepfile(const std::filesystem::path& depfilePath, const std::filesystem::path& primaryOut,
                     const std::filesystem::path& inputPath, const std::vector<std::filesystem::path>& extraDeps) {
  if (depfilePath.empty()) return;
  auto escapeDep = [](const std::filesystem::path& p) {
    std::string s = p.generic_string();
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
      if (c == ' ') out.push_back('\\');
      out.push_back(c);
    }
    return out;
  };

  std::string existing;
  {
    std::ifstream in(depfilePath, std::ios::binary);
    if (in) {
      std::ostringstream ss;
      ss << in.rdbuf();
      existing = ss.str();
    }
  }
  while (!existing.empty() && (existing.back() == '\n' || existing.back() == '\r')) {
    existing.pop_back();
  }
  const std::string targetToken = escapeDep(primaryOut);
  if (existing.empty()) {
    existing = targetToken + ": " + escapeDep(inputPath);
  } else if (const std::size_t colonPos = FindDepfileRuleColon(existing); colonPos != std::string_view::npos) {
    // Frontends target <stem>.tmp.spv (deleted after reflection); rewrite the depfile rule
    // target to primaryOut (<stem>.shader.json) so Ninja/Make DEPFILE tracking matches OUTPUT.
    existing = targetToken + existing.substr(colonPos);
  }
  for (const auto& dep : extraDeps) {
    existing += " ";
    existing += escapeDep(dep);
  }
  existing.push_back('\n');
  WriteTextFile(depfilePath, existing);
}

bool ResolveOutputDir(const CompileOptions& opts, std::filesystem::path& outDir, std::vector<std::string>& errors) {
  outDir = opts.inPlace ? opts.inputPath.parent_path() : opts.outDir;
  if (outDir.empty()) {
    errors.emplace_back("Specify --out-dir <dir> or --in-place.");
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(outDir, ec);
  if (ec) {
    errors.push_back("Failed to create output directory '" + outDir.string() + "': " + ec.message());
    return false;
  }
  return true;
}

}  // namespace

int CompileShader(const CompileOptions& opts, std::vector<std::string>& errors) {
  if (opts.validateMetaOnly) {
    return ValidateManualShaderJson(opts.inputPath, errors) ? 0 : 1;
  }

  std::error_code ec;
  if (!std::filesystem::is_regular_file(opts.inputPath, ec)) {
    errors.push_back("Input file not found: " + opts.inputPath.string());
    return 1;
  }

  const std::string lang = DetectSourceLang(opts.inputPath);
  const std::string stem = opts.shaderName.empty() ? DeriveShaderStem(opts.inputPath) : opts.shaderName;
  std::filesystem::path outDir;
  if (!ResolveOutputDir(opts, outDir, errors)) return 1;

  PrepareDepfilePath(opts.depfilePath);
  const std::filesystem::path tmpSpv = outDir / (stem + ".tmp.spv");
  auto removeTmp = [&]() { std::filesystem::remove(tmpSpv, ec); };
  if (!CompileFrontendToSpirv(opts, lang, stem, tmpSpv, opts.depfilePath, errors) ||
      !ValidateWithSpirvVal(opts, tmpSpv, errors)) {
    removeTmp();
    return 1;
  }

  const auto spvBytes = ReadBinaryFile(tmpSpv);
  if (!spvBytes) {
    errors.push_back("Failed to read compiled SPIR-V: " + tmpSpv.string());
    removeTmp();
    return 1;
  }

  ReflectedShader reflected{};
  reflected.name = stem;
  reflected.sourcePath = FormatPortableSourcePath(opts.inputPath, opts.sourceRoot);
  reflected.sourceLang = lang;
  reflected.contentHash = ComputeSha256Hex(*spvBytes);
  if (!ReflectAndValidateSpirv(*spvBytes, opts.inputPath.string(), reflected, errors)) {
    removeTmp();
    return 1;
  }

  std::vector<std::filesystem::path> extraDeps;
  const bool emitted = EmitAllBackends(opts, stem, tmpSpv, outDir, reflected, extraDeps, errors);
  removeTmp();
  if (!emitted) return 1;

  const std::filesystem::path metaPath = outDir / (stem + ".shader.json");
  if (opts.mergeBackends) {
    MergeExistingBackends(metaPath, reflected);
  }
  if (!WriteTextFile(metaPath, SerializeShaderJson(reflected))) {
    errors.push_back("Failed to write reflection file: " + metaPath.string());
    return 1;
  }
  FinalizeDepfile(opts.depfilePath, metaPath, opts.inputPath, extraDeps);
  return 0;
}

}  // namespace octarine::shaderc
