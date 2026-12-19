#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "General/FileWatcher.h"

class AssetManager;
class MaterialRegistry;

#ifndef OCTARINE_SHIPPED

// Dev-only shader hot reloader polled from FrameLoop::PollHotReload behind
// EngineOptions.hotReloadEnabled. Watches compiled shader artifacts (.shader.json / .frag.*)
// and source shaders (.slang / .glsl / .frag / .hlsl). When a source file changes, spawns
// `octarine-shaderc` asynchronously via SDL_CreateProcessWithProperties targeting only the
// active GPU backend (or logs a one-time warning when the CLI is absent and keeps watching
// compiled artifacts for external rebuilds). Compiled out under OCTARINE_SHIPPED.
class ShaderHotReload {
 public:
  ShaderHotReload() = default;
  ~ShaderHotReload();

  ShaderHotReload(const ShaderHotReload&) = delete;
  ShaderHotReload& operator=(const ShaderHotReload&) = delete;
  ShaderHotReload(ShaderHotReload&& other) noexcept;
  ShaderHotReload& operator=(ShaderHotReload&& other) noexcept;

  void Tick(MaterialRegistry& materials, const AssetManager* assets, float dt, float pollSeconds);
  [[nodiscard]] std::uint64_t ReloadCount() const noexcept { return reload_count_; }

 private:
  struct WatchedTarget {
    std::string shaderId{};
    std::string sourcePath{};
    std::string outDir{};
    std::string stemName{};
    bool isSource = false;
  };

  struct PendingCompile {
    std::string shaderId{};
    SDL_Process* process = nullptr;
    WatchedTarget target{};
    bool needsRecompile = false;
  };

  void TerminatePendingProcesses() noexcept;
  void TrackWatchPath(const std::string& rawPath, const std::string& basePath, const std::string& shaderId,
                      const std::string& stemName, const std::string& outDir, bool isSource);
  void RefreshTracking(const MaterialRegistry& materials, const AssetManager* assets, bool force = false);
  void PollPendingCompiles(MaterialRegistry& materials, const AssetManager* assets);
  void LaunchCompile(const WatchedTarget& target, const MaterialRegistry& materials, const AssetManager* assets);
  [[nodiscard]] std::string ResolveShadercExecutable();

  FileWatcher watcher_{};
  std::unordered_set<std::string> tracked_paths_{};
  std::unordered_map<std::string, WatchedTarget> path_to_target_{};
  std::unordered_set<std::string> suppress_next_artifact_reload_{};
  std::vector<PendingCompile> pending_{};
  std::string cached_shaderc_exe_{};
  std::size_t last_shader_count_ = 0;
  bool shaderc_probed_ = false;
  bool warned_missing_shaderc_ = false;
  float accumulator_ = 0.0f;
  std::uint64_t reload_count_ = 0;
};

#else

class ShaderHotReload {
 public:
  void Tick(MaterialRegistry&, const AssetManager*, float, float) {}
  [[nodiscard]] std::uint64_t ReloadCount() const noexcept { return 0; }
};

#endif
