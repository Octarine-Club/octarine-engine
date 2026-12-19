#include "Engine/ShaderHotReload.h"

#ifndef OCTARINE_SHIPPED

#include <cstdlib>
#include <filesystem>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "General/Logger.h"
#include "Renderer/MaterialRegistry.h"

namespace {

std::string GetEnvVar(const char* name) {
#ifdef _MSC_VER
  char* value = nullptr;
  size_t len = 0;
  const bool ok = _dupenv_s(&value, &len, name) == 0 && value != nullptr;
  const std::string result = ok ? std::string(value) : std::string();
  free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value != nullptr ? std::string(value) : std::string();
#endif
}

std::string CanonicalOrRaw(const std::filesystem::path& p) {
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(p, ec);
  return ec ? p.string() : canon.string();
}

std::string DetectActiveBackendTarget(const MaterialRegistry& materials) {
  SDL_GPUDevice* dev = materials.GpuDevice();
  if (dev == nullptr) {
#if defined(__APPLE__)
    return "msl";
#elif defined(_WIN32)
    return "dxil";
#else
    return "spv";
#endif
  }
  const SDL_GPUShaderFormat fmts = SDL_GetGPUShaderFormats(dev);
  if ((fmts & SDL_GPU_SHADERFORMAT_MSL) != 0U) return "msl";
  if ((fmts & SDL_GPU_SHADERFORMAT_DXIL) != 0U) return "dxil";
#ifdef SDL_GPU_SHADERFORMAT_WGSL
  if ((fmts & SDL_GPU_SHADERFORMAT_WGSL) != 0U) return "wgsl";
#endif
  return "spv";
}

std::string ResolveWatchOutDir(const MaterialRegistry::ShaderWatchInfo& info) {
  if (!info.metaPath.empty()) {
    return std::filesystem::path(info.metaPath).parent_path().string();
  }
  if (!info.binaryPath.empty()) {
    return std::filesystem::path(info.binaryPath).parent_path().string();
  }
  return {};
}

std::string ReadProcessOutput(SDL_Process* proc) {
  std::string output;
  if (SDL_IOStream* stream = SDL_GetProcessOutput(proc); stream != nullptr) {
    std::size_t outSize = 0;
    if (void* outData = SDL_LoadFile_IO(stream, &outSize, false); outData != nullptr) {
      output.assign(static_cast<const char*>(outData), outSize);
      SDL_free(outData);
    }
  }
  return output;
}

std::string ProbeRegularFile(const std::filesystem::path& candidate, const bool canonicalize = true) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(candidate, ec)) return {};
  return canonicalize ? CanonicalOrRaw(candidate) : candidate.string();
}

std::string FindShadercInEnvOrCache(const char* exeName) {
  if (const std::string toolsDir = GetEnvVar("OCTARINE_SHADER_TOOLS_DIR"); !toolsDir.empty()) {
    if (auto found = ProbeRegularFile(std::filesystem::path(toolsDir) / "bin" / exeName); !found.empty()) return found;
    if (auto found = ProbeRegularFile(std::filesystem::path(toolsDir) / exeName); !found.empty()) return found;
  }
  if (auto found = ProbeRegularFile(std::filesystem::path("build") / "tools" / "octarine-shaderc" / "bin" / exeName);
      !found.empty()) {
    return found;
  }
#if defined(_WIN32)
  const std::string homeEnv = GetEnvVar("USERPROFILE");
#else
  const std::string homeEnv = GetEnvVar("HOME");
#endif
  if (!homeEnv.empty()) {
    return ProbeRegularFile(std::filesystem::path(homeEnv) / ".cache" / "octarine" / "shader-tools" / "bin" / exeName);
  }
  return {};
}

void AppendIncludeDirIfExists(std::vector<std::string>& args, std::unordered_set<std::string>& addedDirs,
                              const std::filesystem::path& candidate) {
  std::error_code ec;
  if (candidate.empty() || !std::filesystem::is_directory(candidate, ec)) return;
  const std::string canon = CanonicalOrRaw(candidate);
  if (addedDirs.insert(canon).second) {
    args.emplace_back("-I");
    args.push_back(canon);
  }
}

std::vector<std::string> BuildCompileArgs(const std::string& exe, const std::string& stemName,
                                          const std::string& outDirHint, const std::string& sourcePath,
                                          const MaterialRegistry& materials, const AssetManager* assets) {
  const std::string backend = DetectActiveBackendTarget(materials);
  const std::string outDir =
      !outDirHint.empty() ? outDirHint : std::filesystem::path(sourcePath).parent_path().string();
  std::vector<std::string> args = {exe,    "--name",    stemName, "--out-dir",
                                   outDir, "--targets", backend,  "--merge-backends"};
  std::unordered_set<std::string> addedIncDirs;
  if (assets != nullptr && !assets->GetBasePath().empty()) {
    args.emplace_back("--source-root");
    args.push_back(assets->GetBasePath());
    AppendIncludeDirIfExists(args, addedIncDirs, std::filesystem::path(assets->GetBasePath()) / "shaders" / "lib");
  }
  const auto shadercRoot = std::filesystem::path(exe).parent_path().parent_path();
  AppendIncludeDirIfExists(args, addedIncDirs, shadercRoot / "share" / "octarine" / "shaders" / "lib");
  AppendIncludeDirIfExists(args, addedIncDirs, shadercRoot / "shaders" / "lib");
  if (const char* base = SDL_GetBasePath(); base != nullptr) {
    AppendIncludeDirIfExists(args, addedIncDirs, std::filesystem::path(base) / "shaders" / "lib");
  }
  AppendIncludeDirIfExists(args, addedIncDirs, std::filesystem::path("shaders") / "lib");
  args.push_back(sourcePath);
  return args;
}

}  // namespace

void ShaderHotReload::TerminatePendingProcesses() noexcept {
  for (auto& p : pending_) {
    if (p.process != nullptr) {
      SDL_KillProcess(p.process, false);
      SDL_DestroyProcess(p.process);
      p.process = nullptr;
    }
  }
  pending_.clear();
}

ShaderHotReload::~ShaderHotReload() { TerminatePendingProcesses(); }

ShaderHotReload::ShaderHotReload(ShaderHotReload&& other) noexcept { *this = std::move(other); }

ShaderHotReload& ShaderHotReload::operator=(ShaderHotReload&& other) noexcept {
  if (this != &other) {
    TerminatePendingProcesses();
    watcher_ = std::move(other.watcher_);
    tracked_paths_ = std::move(other.tracked_paths_);
    path_to_target_ = std::move(other.path_to_target_);
    suppress_next_artifact_reload_ = std::move(other.suppress_next_artifact_reload_);
    pending_ = std::move(other.pending_);
    cached_shaderc_exe_ = std::move(other.cached_shaderc_exe_);
    last_shader_count_ = std::exchange(other.last_shader_count_, 0U);
    shaderc_probed_ = std::exchange(other.shaderc_probed_, false);
    warned_missing_shaderc_ = std::exchange(other.warned_missing_shaderc_, false);
    accumulator_ = std::exchange(other.accumulator_, 0.0f);
    reload_count_ = std::exchange(other.reload_count_, 0U);
  }
  return *this;
}

std::string ShaderHotReload::ResolveShadercExecutable() {
  if (shaderc_probed_) return cached_shaderc_exe_;
  shaderc_probed_ = true;

  if (const std::string envExe = GetEnvVar("OCTARINE_SHADERC"); !envExe.empty()) {
    if (auto found = ProbeRegularFile(envExe); !found.empty()) {
      cached_shaderc_exe_ = std::move(found);
      return cached_shaderc_exe_;
    }
  }
#if defined(_WIN32)
  const char* kExeName = "octarine-shaderc.exe";
#else
  const char* kExeName = "octarine-shaderc";
#endif
  if (const char* base = SDL_GetBasePath(); base != nullptr) {
    if (auto found = ProbeRegularFile(std::filesystem::path(base) / kExeName, false); !found.empty()) {
      cached_shaderc_exe_ = std::move(found);
      return cached_shaderc_exe_;
    }
  }
  cached_shaderc_exe_ = FindShadercInEnvOrCache(kExeName);
  return cached_shaderc_exe_;
}

void ShaderHotReload::TrackWatchPath(const std::string& rawPath, const std::string& basePath,
                                     const std::string& shaderId, const std::string& stemName,
                                     const std::string& outDir, const bool isSource) {
  if (rawPath.empty()) return;
  std::error_code ec;
  std::filesystem::path p(rawPath);
  if (p.is_relative() && !basePath.empty()) {
    const auto joined = std::filesystem::path(basePath) / p;
    if (std::filesystem::is_regular_file(joined, ec)) {
      p = joined;
    }
  }
  if (!std::filesystem::is_regular_file(p, ec)) return;
  const std::string canon = CanonicalOrRaw(p);
  if (tracked_paths_.insert(canon).second) {
    watcher_.Track(canon);
  }
  path_to_target_[canon] = WatchedTarget{shaderId, canon, outDir, stemName, isSource};
}

void ShaderHotReload::RefreshTracking(const MaterialRegistry& materials, const AssetManager* assets, const bool force) {
  const std::size_t count = materials.GetShaderCount();
  if (!force && count == last_shader_count_) return;
  last_shader_count_ = count;

  const std::string basePath = (assets != nullptr) ? assets->GetBasePath() : std::string{};
  for (std::size_t i = 1; i <= count; ++i) {
    const auto info = materials.GetShaderWatchInfo(static_cast<MaterialRegistry::ShaderHandle>(i));
    if (!info.has_value()) continue;
    const std::string outDir = ResolveWatchOutDir(*info);
    const std::string rawStem = std::filesystem::path(info->stemPath).filename().string();
    const std::string stem = rawStem.empty() ? info->id : rawStem;
    TrackWatchPath(info->metaPath, basePath, info->id, stem, outDir, false);
    TrackWatchPath(info->binaryPath, basePath, info->id, stem, outDir, false);
    TrackWatchPath(info->sourcePath, basePath, info->id, stem, outDir, true);
  }
}

void ShaderHotReload::LaunchCompile(const WatchedTarget& target, const MaterialRegistry& materials,
                                    const AssetManager* assets) {
  const std::string exe = ResolveShadercExecutable();
  if (exe.empty()) {
    if (!warned_missing_shaderc_) {
      warned_missing_shaderc_ = true;
      Logger::Warn(
          "ShaderHotReload: 'octarine-shaderc' not found (set OCTARINE_SHADERC); "
          "watching compiled .shader.json/.frag.* artifacts for external rebuilds.");
    }
    return;
  }

  for (auto& p : pending_) {
    if (p.shaderId == target.shaderId) {
      p.needsRecompile = true;
      p.target = target;
      return;  // Queue a follow-up compile once the in-flight compile exits.
    }
  }

  const std::vector<std::string> ownedArgs =
      BuildCompileArgs(exe, target.stemName, target.outDir, target.sourcePath, materials, assets);

  std::vector<const char*> cArgs;
  cArgs.reserve(ownedArgs.size() + 1);
  for (const auto& a : ownedArgs) cArgs.push_back(a.c_str());
  cArgs.push_back(nullptr);

  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(cArgs.data()));
  SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
  SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
  SDL_Process* proc = SDL_CreateProcessWithProperties(props);
  SDL_DestroyProperties(props);

  if (proc == nullptr) {
    Logger::Error("ShaderHotReload: failed to spawn octarine-shaderc: " + std::string(SDL_GetError()));
    return;
  }
  pending_.push_back(PendingCompile{target.shaderId, proc, target, false});
}

void ShaderHotReload::PollPendingCompiles(MaterialRegistry& materials, const AssetManager* assets) {
  std::vector<WatchedTarget> requeueTargets;
  for (auto it = pending_.begin(); it != pending_.end();) {
    int exitCode = 0;
    if (!SDL_WaitProcess(it->process, false, &exitCode)) {
      ++it;
      continue;
    }
    const std::string output = ReadProcessOutput(it->process);
    SDL_DestroyProcess(it->process);

    if (exitCode == 0 && materials.ReloadShader(it->shaderId)) {
      ++reload_count_;
      suppress_next_artifact_reload_.insert(it->shaderId);
      RefreshTracking(materials, assets, true);
    } else if (exitCode != 0) {
      Logger::Error("ShaderHotReload: compilation failed for '" + it->shaderId +
                    "' (keeping previous shader active):\n" + output);
    }
    if (it->needsRecompile) {
      requeueTargets.push_back(it->target);
    }
    it = pending_.erase(it);
  }
  for (const auto& nextTarget : requeueTargets) {
    LaunchCompile(nextTarget, materials, assets);
  }
}

void ShaderHotReload::Tick(MaterialRegistry& materials, const AssetManager* assets, const float dt,
                           const float pollSeconds) {
  PollPendingCompiles(materials, assets);
  accumulator_ += dt;
  if (accumulator_ < pollSeconds) return;
  accumulator_ = 0.0f;

  RefreshTracking(materials, assets);
  const auto changed = watcher_.Poll();
  if (changed.empty()) return;

  std::unordered_set<std::string> reloadedIds;
  for (const auto& rawChanged : changed) {
    const auto it = path_to_target_.find(rawChanged);
    if (it == path_to_target_.end()) continue;
    const WatchedTarget& target = it->second;
    if (target.isSource) {
      LaunchCompile(target, materials, assets);
    } else if (reloadedIds.insert(target.shaderId).second) {
      if (suppress_next_artifact_reload_.erase(target.shaderId) > 0U) {
        continue;
      }
      if (materials.ReloadShader(target.shaderId)) {
        ++reload_count_;
      }
    }
  }
}

#endif
