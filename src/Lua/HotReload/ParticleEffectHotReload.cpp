#include "Lua/HotReload/ParticleEffectHotReload.h"

#ifndef OCTARINE_SHIPPED

#include <filesystem>
#include <system_error>
#include <utility>

#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/Particles/ParticlePresetLoader.h"

namespace octarine::particles {

namespace {

[[nodiscard]] std::filesystem::path CanonicalOrNormalizedPath(const std::filesystem::path& inputPath) {
  if (inputPath.empty()) {
    return {};
  }
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(inputPath, ec);
  return (ec ? inputPath : canon).lexically_normal();
}

[[nodiscard]] std::string NormalizePathKey(const std::filesystem::path& inputPath) {
  const std::filesystem::path norm = CanonicalOrNormalizedPath(inputPath);
  return norm.empty() ? std::string{} : octarine::PathToGenericUtf8(norm);
}

}  // namespace

void ParticleEffectHotReload::WatchFile(std::string resolvedPath, const bool sceneScoped) {
  if (resolvedPath.empty()) {
    return;
  }
  const std::filesystem::path normPath = CanonicalOrNormalizedPath(octarine::Utf8Path(resolvedPath));
  const std::string key = octarine::PathToGenericUtf8(normPath);
  if (key.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::exists(normPath, ec)) {
    return;
  }
  if (const auto it = watched_.find(key); it != watched_.end()) {
    if (!sceneScoped) {
      it->second.sceneScoped = false;
    }
    return;
  }
  std::string watchPath = octarine::PathToUtf8(normPath);
  watcher_.Track(watchPath);
  watched_.emplace(key, WatchedEntry{std::move(resolvedPath), std::move(watchPath), sceneScoped});
}

void ParticleEffectHotReload::UnwatchSceneScoped() {
  for (auto it = watched_.begin(); it != watched_.end();) {
    if (it->second.sceneScoped) {
      watcher_.Untrack(it->second.watchPath);
      suppressNext_.erase(it->first);
      it = watched_.erase(it);
    } else {
      ++it;
    }
  }
}

void ParticleEffectHotReload::Clear() {
  for (const auto& [key, entry] : watched_) {
    static_cast<void>(key);
    watcher_.Untrack(entry.watchPath);
  }
  watched_.clear();
  suppressNext_.clear();
  accumulator_ = 0.0F;
}

void ParticleEffectHotReload::SuppressNextReload(const std::string_view resolvedPath) {
  if (resolvedPath.empty()) {
    return;
  }
  SuppressNextReload(octarine::Utf8Path(resolvedPath));
}

void ParticleEffectHotReload::SuppressNextReload(const std::filesystem::path& path) {
  if (path.empty()) {
    return;
  }
  const std::string key = NormalizePathKey(path);
  if (!key.empty()) {
    suppressNext_.insert(key);
  }
}

std::uint32_t ParticleEffectHotReload::Tick(ParticleWorld& world, const AssetManager* assets, const float deltaTime,
                                            const float pollSeconds) {
  if (watched_.empty() || deltaTime < 0.0F) {
    return 0U;
  }
  accumulator_ += deltaTime;
  if (pollSeconds > 0.0F && accumulator_ < pollSeconds) {
    return 0U;
  }
  accumulator_ = 0.0F;
  return PollNow(world, assets);
}

std::uint32_t ParticleEffectHotReload::PollNow(ParticleWorld& world, const AssetManager* assets) {
  if (watcher_.Empty()) {
    return 0U;
  }
  const auto changed = watcher_.Poll();
  if (changed.empty()) {
    return 0U;
  }

  std::uint32_t reloaded = 0U;
  for (const std::string& rawChanged : changed) {
    const std::string key = NormalizePathKey(octarine::Utf8Path(rawChanged));
    if (suppressNext_.erase(key) > 0U) {
      continue;
    }
    const auto it = watched_.find(key);
    if (it == watched_.end()) {
      continue;
    }
    const LoadPresetsResult res = LoadPresetsFromFile(world, assets, it->second.rawPath, it->second.sceneScoped);
    if (res.ok) {
      ++reloaded;
      ++reloadCount_;
      Logger::Info("Particle hot reload: " + key + " (" + std::to_string(res.loadedCount) + " effects)");
    }
  }
  return reloaded;
}

}  // namespace octarine::particles

#endif  // OCTARINE_SHIPPED
