#pragma once
#include <cstdint>
#include <vector>

using EcsId = std::uint64_t;

using EntityID = EcsId;

using ComponentID = EcsId;

using ArchetypeID = EcsId;

using RelationshipID = EcsId;

constexpr unsigned int kPairRelationshipOffset = 32;

using ArchetypeType = std::vector<ComponentID>;

struct Pair {
  EcsId id;

  explicit Pair(const EcsId t_id) : id(t_id) {}

  [[nodiscard]] std::uint32_t GetTarget() const { return static_cast<std::uint32_t>(id); }
  [[nodiscard]] std::uint32_t GetRelationship() const {
    return static_cast<std::uint32_t>(id >> kPairRelationshipOffset);
  }
};

// Tag indicating entity should be parked in EntityPoolManager on despawn.
struct PoolableTag {};