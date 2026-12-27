#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "General/FileWatcher.h"

class AssetManager;

namespace octarine::particles {

class ParticleWorld;

#ifndef OCTARINE_SHIPPED

// Dev-time hot reloader for .particles.lua files. Watches loaded preset files via FileWatcher,
// re-parses in the sandboxed loader on mtime change, re-bakes 65-sample LUTs, and upserts in-place
// preserving EffectId and live ParticleHandle instances. Compiled to a no-op stub under OCTARINE_SHIPPED.
class ParticleEffectHotReload {
 public:
  void WatchFile(std::string resolvedPath, bool sceneScoped = false);
  void UnwatchSceneScoped();
  void Clear();
  void SuppressNextReload(std::string_view resolvedPath);
  void SuppressNextReload(const std::string& resolvedPath) { SuppressNextReload(std::string_view(resolvedPath)); }
  void SuppressNextReload(const char* resolvedPath) {
    if (resolvedPath != nullptr) {
      SuppressNextReload(std::string_view(resolvedPath));
    }
  }
  void SuppressNextReload(const std::filesystem::path& path);

  std::uint32_t Tick(ParticleWorld& world, const AssetManager* assets, float deltaTime, float pollSeconds);
  std::uint32_t PollNow(ParticleWorld& world, const AssetManager* assets);

  [[nodiscard]] std::uint64_t ReloadCount() const noexcept { return reloadCount_; }

 private:
  struct WatchedEntry {
    std::string rawPath{};
    std::string watchPath{};
    bool sceneScoped = false;
  };

  FileWatcher watcher_{};
  std::unordered_map<std::string, WatchedEntry> watched_{};
  std::unordered_set<std::string> suppressNext_{};
  float accumulator_ = 0.0F;
  std::uint64_t reloadCount_ = 0ULL;
};

#else

class ParticleEffectHotReload {
 public:
  void WatchFile(std::string, bool = false) {}
  void UnwatchSceneScoped() {}
  void Clear() {}
  void SuppressNextReload(std::string_view) {}
  void SuppressNextReload(const std::string&) {}
  void SuppressNextReload(const char*) {}
  void SuppressNextReload(const std::filesystem::path&) {}

  std::uint32_t Tick(ParticleWorld&, const AssetManager*, float, float) { return 0U; }
  std::uint32_t PollNow(ParticleWorld&, const AssetManager*) { return 0U; }

  [[nodiscard]] std::uint64_t ReloadCount() const noexcept { return 0ULL; }
};

#endif

}  // namespace octarine::particles
