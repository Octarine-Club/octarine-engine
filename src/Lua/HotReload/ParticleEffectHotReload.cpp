#include "Lua/HotReload/ParticleEffectHotReload.h"

#ifndef OCTARINE_SHIPPED

#include <filesystem>
#include <system_error>
#include <utility>

#include "General/Logger.h"
#include "Lua/Particles/ParticlePresetLoader.h"

namespace octarine::particles {

namespace {

[[nodiscard]] std::string CanonicalOrRaw(const std::string_view path) {
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
  return ec ? std::string(path) : canon.string();
}

}  // namespace

void ParticleEffectHotReload::WatchFile(std::string resolvedPath, const bool sceneScoped) {
  if (resolvedPath.empty()) {
    return;
  }
  const std::string canon = CanonicalOrRaw(resolvedPath);
  std::error_code ec;
  if (!std::filesystem::exists(std::filesystem::path(canon), ec)) {
    return;
  }
  if (const auto it = watched_.find(canon); it != watched_.end()) {
    if (!sceneScoped) {
      it->second.sceneScoped = false;
    }
    return;
  }
  watcher_.Track(canon);
  watched_.emplace(canon, WatchedEntry{std::move(resolvedPath), sceneScoped});
}

void ParticleEffectHotReload::UnwatchSceneScoped() {
  for (auto it = watched_.begin(); it != watched_.end();) {
    if (it->second.sceneScoped) {
      watcher_.Untrack(it->first);
      suppressNext_.erase(it->first);
      it = watched_.erase(it);
    } else {
      ++it;
    }
  }
}

void ParticleEffectHotReload::Clear() {
  for (const auto& [canon, entry] : watched_) {
    static_cast<void>(entry);
    watcher_.Untrack(canon);
  }
  watched_.clear();
  suppressNext_.clear();
  accumulator_ = 0.0F;
}

void ParticleEffectHotReload::SuppressNextReload(const std::string_view resolvedPath) {
  if (resolvedPath.empty()) {
    return;
  }
  suppressNext_.insert(CanonicalOrRaw(resolvedPath));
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
  for (const std::string& canon : changed) {
    if (suppressNext_.erase(canon) > 0U) {
      continue;
    }
    const auto it = watched_.find(canon);
    if (it == watched_.end()) {
      continue;
    }
    const LoadPresetsResult res = LoadPresetsFromFile(world, assets, it->second.rawPath, it->second.sceneScoped);
    if (res.ok) {
      ++reloaded;
      ++reloadCount_;
      Logger::Info("Particle hot reload: " + canon + " (" + std::to_string(res.loadedCount) + " effects)");
    }
  }
  return reloaded;
}

}  // namespace octarine::particles

#endif  // OCTARINE_SHIPPED
