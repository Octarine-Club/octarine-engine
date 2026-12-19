#pragma once

#include <SDL3_mixer/SDL_mixer.h>

#include <cstdint>
#include <functional>
#include <unordered_map>

#include "Components/AudioSourceComponent.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"
#include "ECS/Registry.h"

// Cache mapping Entity to its assigned MIX_Track* and track-pool generation.
// Decouples backend audio handles from AudioSinkComponent data while allowing
// SpatialAudioSystem, DopplerSystem, and AudioCullingSystem to resolve active tracks each frame.
//
// Stored as a Registry singleton and cleared on scene unload. Single-threaded access:
// audio systems execute sequentially.
class AudioTrackCache {
 public:
  struct Entry {
    MIX_Track* track = nullptr;
    std::uint32_t generation = 0;
  };

  void Store(Entity entity, MIX_Track* track, std::uint32_t generation) { entries_[entity.id] = {track, generation}; }

  // The live MIX_Track* cached for this entity, or nullptr if none.
  [[nodiscard]] MIX_Track* Track(Entity entity) const {
    const auto it = entries_.find(entity.id);
    return it != entries_.end() ? it->second.track : nullptr;
  }

  // The full (track, generation) entry, or nullptr if absent - used for the pool-ownership check.
  [[nodiscard]] const Entry* Lookup(Entity entity) const {
    const auto it = entries_.find(entity.id);
    return it != entries_.end() ? &it->second : nullptr;
  }

  void Forget(Entity entity) { entries_.erase(entity.id); }

  void Clear() { entries_.clear(); }

  void SetStopCallback(std::function<void(const Entry&)> cb) { stop_callback_ = std::move(cb); }

  // Stops and forgets any cached tracks whose emitter entity was destroyed or lost its
  // AudioSourceComponent mid-scene (so looping BGM/SFX entities never leak after blam()).
  void PruneDeadEntities(const Registry& registry) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      const Entity entity{it->first};
      if (!registry.IsAlive(entity) || !registry.HasComponent<AudioSourceComponent>(entity)) {
        if (stop_callback_) {
          stop_callback_(it->second);
        }
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
  }

 private:
  std::unordered_map<EcsId, Entry> entries_;
  std::function<void(const Entry&)> stop_callback_;
};
