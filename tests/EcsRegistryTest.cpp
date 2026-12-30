// Correctness checks for the ECS Registry — the spine every system rides on. Archetype-migration
// bugs corrupt component data silently, so these assert the round-trips and transitions directly.
// gtest-free; exit code = failed-check count. Registered with ctest as EcsRegistryTest.
//
// Links the ECS core only (Registry.cpp + Logger.cpp) — no SDL/window — exactly like the
// benchmark target. Uses local POD component structs (same approach as EntityPoolBenchmark.cpp)
// so the test is independent of the real Components/ headers.

#include <atomic>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ECS/CommandBuffer.h"
#include "ECS/Query.h"  // full ComponentQuery definition for CreateQuery / ForEach
#include "ECS/Registry.h"
#include "General/ThreadPool.h"
#include "TestHarness.h"

using octarine::test::Check;

namespace {
struct Position {
  float x = 0.0f;
  float y = 0.0f;
};
struct Velocity {
  float dx = 0.0f;
  float dy = 0.0f;
};
struct Health {
  int hp = 0;
};

struct HighThresholdSystem {
  static constexpr size_t kParallelSerialThreshold = 32768;
  std::thread::id callerId{};
  std::atomic<size_t>* count = nullptr;
  std::atomic<bool>* ranOffCallerThread = nullptr;

  void operator()(Position& pos) const {
    pos.x += 1.0f;
    count->fetch_add(1, std::memory_order_relaxed);
    if (std::this_thread::get_id() != callerId) {
      ranOffCallerThread->store(true, std::memory_order_relaxed);
    }
  }
};

struct DefaultThresholdSystem {
  void operator()(Position&) const {}
};
}  // namespace

OCTARINE_TEST_SUITE(EcsRegistryTest) {
  // Add / Has / Get round-trip.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    Check(registry.IsAlive(e), "freshly created entity is alive");
    Check(!registry.HasComponent<Position>(e), "no component before AddComponent");

    registry.AddComponent(e, Position{1.0f, 2.0f});
    Check(registry.HasComponent<Position>(e), "HasComponent true after AddComponent");
    Check(registry.GetComponent<Position>(e).x == 1.0f && registry.GetComponent<Position>(e).y == 2.0f,
          "GetComponent round-trips the stored value");
  }

  // Archetype migration: adding a second component preserves the first; removing one keeps the other.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{3.0f, 4.0f});
    registry.AddComponent(e, Velocity{5.0f, 6.0f});  // archetype {Position} -> {Position, Velocity}
    Check(registry.HasComponent<Position>(e) && registry.HasComponent<Velocity>(e),
          "entity holds both components after second add");
    Check(registry.GetComponent<Position>(e).x == 3.0f, "first component value survives archetype migration");
    Check(registry.GetComponent<Velocity>(e).dx == 5.0f, "second component value placed correctly");

    registry.RemoveComponent<Position>(e);  // {Position, Velocity} -> {Velocity}
    Check(!registry.HasComponent<Position>(e), "removed component is gone");
    Check(registry.HasComponent<Velocity>(e) && registry.GetComponent<Velocity>(e).dy == 6.0f,
          "untouched component intact after a removal migration");
  }

  // Re-adding an existing component assigns over the live slot (no duplicate, value replaced).
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{1.0f, 1.0f});
    const ArchetypeID before = registry.GetArchetypeID(e);
    registry.AddComponent(e, Position{9.0f, 9.0f});  // re-add path
    Check(registry.GetComponent<Position>(e).x == 9.0f, "re-add assigns over the existing slot");
    Check(registry.GetArchetypeID(e) == before, "re-add does not change the archetype");
  }

  // CreateEntityWithBundle lands in the same end-state as incremental adds.
  {
    Registry registry;
    const Entity bundled = registry.CreateEntityWithBundle(Position{7.0f, 8.0f}, Velocity{1.0f, 2.0f});
    Check(registry.HasComponent<Position>(bundled) && registry.HasComponent<Velocity>(bundled),
          "bundle create lands all components");
    Check(registry.GetComponent<Position>(bundled).y == 8.0f, "bundle component value correct");

    const Entity incremental = registry.CreateEntity();
    registry.AddComponent(incremental, Position{0.0f, 0.0f});
    registry.AddComponent(incremental, Velocity{0.0f, 0.0f});
    Check(registry.GetArchetypeID(bundled) == registry.GetArchetypeID(incremental),
          "bundle create reaches the same archetype as incremental adds");
  }

  // Blam dedup + deferred destruction via Update.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});
    registry.QueueBlamEntity(e);
    registry.QueueBlamEntity(e);  // duplicate within the frame — must collapse to one blam
    Check(registry.IsAlive(e), "queued blam is deferred until Update");
    registry.Update(1.0f / 60.0f);
    Check(!registry.IsAlive(e), "entity is destroyed after Update processes the blam queue");
    Check(!registry.HasComponent<Position>(e), "destroyed entity reports no components");
    registry.Update(1.0f / 60.0f);  // second Update must not double-process the (now empty) queue
    Check(!registry.IsAlive(e), "stale handle stays invalid across further updates");
  }

  // Despawn dedup + deferred destruction via Update.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});
    registry.QueueDespawnEntity(e);
    registry.QueueDespawnEntity(e);  // duplicate within the frame — must collapse to one despawn
    Check(registry.IsAlive(e), "queued despawn is deferred until Update");
    registry.Update(1.0f / 60.0f);
    Check(!registry.IsAlive(e), "entity is destroyed after Update processes the despawn queue");
    registry.ValidateInvariants();
  }

  // Immediate-BlamEntity + slot-recycle same-frame generation queueing.
  {
    Registry registry;
    const Entity e1 = registry.CreateEntity();
    registry.AddComponent(e1, Position{1.0f, 1.0f});
    const uint32_t slot1 = e1.GetId();
    registry.QueueBlamEntity(e1);
    registry.BlamEntity(e1);
    Check(!registry.IsAlive(e1), "e1 is destroyed immediately");

    // Stale call on dead entity e1 must be ignored and not corrupt the slot's tracking
    registry.QueueBlamEntity(e1);

    const Entity e2 = registry.CreateEntity();
    Check(e2.GetId() == slot1, "recycled base slot matches e1");
    Check(e2.id != e1.id, "recycled entity has incremented generation");
    registry.AddComponent(e2, Position{2.0f, 2.0f});
    registry.QueueBlamEntity(e2);
    // Another stale e1 call must not clobber e2's queued state
    registry.QueueBlamEntity(e1);
    Check(registry.IsAlive(e2), "recycled entity e2 is alive before update");
    registry.Update(1.0f / 60.0f);
    Check(!registry.IsAlive(e2), "recycled entity e2 was properly destroyed by queued blam");
    registry.ValidateInvariants();
  }

  // Bundle creation with multiple components.
  {
    Registry registry;
    const Entity e = registry.CreateEntityWithBundle(Position{10.0f, 20.0f}, Velocity{1.0f, 2.0f});
    Check(registry.IsAlive(e), "bundle entity is alive");
    Check(registry.IsActive(e), "bundle entity starts active");
    Check(registry.HasComponent<Position>(e), "bundle has Position");
    Check(registry.HasComponent<Velocity>(e), "bundle has Velocity");
    Check(registry.GetComponent<Position>(e).x == 10.0f, "bundle Position value matches");
    Check(registry.GetComponent<Velocity>(e).dx == 1.0f, "bundle Velocity value matches");
    registry.ValidateInvariants();
  }

  // Queries visit exactly the matching set.
  {
    Registry registry;
    for (int i = 0; i < 3; ++i) {
      const Entity e = registry.CreateEntity();
      registry.AddComponent(e, Position{static_cast<float>(i), 0.0f});
    }
    for (int i = 0; i < 2; ++i) {
      const Entity e = registry.CreateEntity();
      registry.AddComponent(e, Velocity{0.0f, 0.0f});  // no Position — must be skipped
    }
    int seen = 0;
    const auto query = registry.CreateQuery<Position>();
    query->ForEach([&](Position&) { ++seen; });
    Check(seen == 3, "query<Position> visits exactly the entities that have Position");
  }

  // Activate / Deactivate move across the active partition without crossing archetypes.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});
    const ArchetypeID archetype = registry.GetArchetypeID(e);
    Check(registry.IsActive(e), "new entity starts active");

    registry.Deactivate(e);
    Check(!registry.IsActive(e) && registry.IsAlive(e), "deactivated entity is inactive but still alive");
    Check(registry.GetArchetypeID(e) == archetype, "deactivate does not change the archetype");
    int seenAfterDeactivate = 0;
    const auto query = registry.CreateQuery<Position>();
    query->ForEach([&](Position&) { ++seenAfterDeactivate; });
    Check(seenAfterDeactivate == 0, "default query skips deactivated entities");

    registry.Activate(e);
    Check(registry.IsActive(e), "reactivated entity is active again");
  }

  // Tags: string and typed, add / has / remove.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddTag(e, "enemy");
    Check(registry.HasTag(e, "enemy"), "string tag present after AddTag");
    Check(!registry.HasTag(e, "boss"), "unrelated string tag absent");
    registry.RemoveTag(e, "enemy");
    Check(!registry.HasTag(e, "enemy"), "string tag gone after RemoveTag");

    struct Frozen {};
    registry.AddTag<Frozen>(e);
    Check(registry.HasTag<Frozen>(e), "typed tag present after AddTag<T>");
    registry.RemoveTag<Frozen>(e);
    Check(!registry.HasTag<Frozen>(e), "typed tag gone after RemoveTag<T>");
  }

  // Singletons: Set / Get / TryGet.
  {
    Registry registry;
    Check(registry.TryGet<Health>() == nullptr, "TryGet returns nullptr before Set");
    registry.Set<Health>(Health{42});
    Check(registry.Get<Health>().hp == 42, "Get returns the Set value");
    Check(registry.TryGet<Health>() != nullptr && registry.TryGet<Health>()->hp == 42,
          "TryGet returns the live singleton after Set");
  }

  // Archetype generation bumps on a new shape, stays stable for a repeated shape.
  {
    Registry registry;
    const Entity a = registry.CreateEntity();
    const uint64_t gen0 = registry.ArchetypeGeneration();
    registry.AddComponent(a, Position{0.0f, 0.0f});  // creates archetype {Position}
    const uint64_t gen1 = registry.ArchetypeGeneration();
    Check(gen1 > gen0, "ArchetypeGeneration bumps when a new archetype is created");

    const Entity b = registry.CreateEntity();
    registry.AddComponent(b, Position{0.0f, 0.0f});  // same shape — no new archetype
    Check(registry.ArchetypeGeneration() == gen1, "ArchetypeGeneration stable for a repeated shape");
  }

  // System ordering: unconstrained registration order, After edges, lazy re-sort.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});

    std::string order;
    auto a = registry.RegisterSystem<Position>([&order](Position&) { order += 'a'; });
    auto b = registry.RegisterSystem<Position>([&order](Position&) { order += 'b'; });
    auto c = registry.RegisterSystem<Position>([&order](Position&) { order += 'c'; });

    registry.Update(1.0f / 60.0f);
    octarine::test::CheckEq(order, "abc", "unconstrained systems run in registration order");

    // Edge added after the first Update must trigger a re-sort: a now runs after c, while the
    // unconstrained b keeps its registration position via the SystemId tiebreak.
    order.clear();
    registry.Order(a).After(c);
    registry.Update(1.0f / 60.0f);
    octarine::test::CheckEq(order, "bca", "After edge respected; tiebreak keeps registration order");
    (void)b;
  }

  // System ordering: Before edge flips an order that registration alone would produce.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});

    std::string order;
    auto first = registry.RegisterSystem<Position>([&order](Position&) { order += '1'; });
    auto second = registry.RegisterSystem<Position>([&order](Position&) { order += '2'; });
    registry.Order(second).Before(first);
    registry.Update(1.0f / 60.0f);
    octarine::test::CheckEq(order, "21", "Before edge respected regardless of registration order");
  }

  // System ordering: a constraint cycle throws on Update instead of running a bogus order.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{0.0f, 0.0f});

    auto a = registry.RegisterSystem<Position>([](Position&) {});
    auto b = registry.RegisterSystem<Position>([](Position&) {});
    registry.Order(a).After(b);
    registry.Order(b).After(a);
    bool threw = false;
    try {
      registry.Update(1.0f / 60.0f);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    Check(threw, "ordering cycle detected and thrown on Update");
  }

  // Incremental query matching: a long-lived query updated across archetype churn must see
  // exactly the same entities as a freshly-built query (which takes the full-rebuild path).
  {
    Registry registry;
    auto incremental = registry.CreateQuery<Position>();
    incremental->Update();  // matches nothing yet; caches the current generation

    // Churn: mint several new archetypes after the query's last Update — some matching
    // (Position-bearing) and some not (Velocity-only / tag-only shapes).
    for (int i = 0; i < 5; ++i) {
      const Entity e = registry.CreateEntityWithBundle(Position{static_cast<float>(i), 0.0f});
      registry.AddTag(e, "shape_" + std::to_string(i));  // unique tag → unique archetype
    }
    const Entity v = registry.CreateEntity();
    registry.AddComponent(v, Velocity{1.0f, 1.0f});  // non-matching archetype

    incremental->Update();  // incremental append path
    auto fresh = registry.CreateQuery<Position>();
    fresh->Update();  // full-rebuild path

    int incrementalCount = 0;
    int freshCount = 0;
    incremental->ForEach([&](Position&) { ++incrementalCount; });
    fresh->ForEach([&](Position&) { ++freshCount; });
    Check(incrementalCount == 5, "incrementally-updated query sees all post-creation archetypes");
    Check(incrementalCount == freshCount, "incremental match equals a fresh full-scan match");

    // Filter change after churn forces a full re-match that honours the exclusion everywhere.
    incremental->WithoutTag("shape_0");
    incremental->Update();
    int excludedCount = 0;
    incremental->ForEach([&](Position&) { ++excludedCount; });
    Check(excludedCount == 4, "WithoutTag after churn full-rebuilds with the exclusion applied");

    // New archetypes carrying the excluded tag must not leak in through the incremental path.
    const Entity later = registry.CreateEntityWithBundle(Position{9.0f, 9.0f}, Velocity{0.0f, 0.0f});
    registry.AddTag(later, "shape_0");
    incremental->Update();
    int afterLeakCheck = 0;
    incremental->ForEach([&](Position&) { ++afterLeakCheck; });
    Check(afterLeakCheck == 4, "incremental append still applies WithoutTag exclusions");
  }

  // Empty chunk pruning: archetypes with all entities destroyed prune chunks to zero.
  {
    Registry registry;
    const Entity e = registry.CreateEntityWithBundle(Position{1.0f, 2.0f}, Velocity{3.0f, 4.0f});
    const Archetype* arch = registry.GetEntityLocation(e).archetype;
    Check(arch != nullptr, "archetype exists for bundled entity");
    Check(arch->GetChunkCount() == 1, "freshly populated archetype allocates 1 chunk");
    Check(arch->GetEntityCount() == 1, "archetype reports 1 entity");
    Check(!arch->IsEmpty(), "archetype is not empty");

    registry.BlamEntity(e);
    Check(arch->GetChunkCount() == 0, "blamming the last entity prunes chunk to zero");
    Check(arch->GetEntityCount() == 0, "archetype entity count drops to 0");
    Check(arch->IsEmpty(), "archetype reports empty after chunk pruning");

    // Adding a new entity to an empty archetype re-allocates a chunk cleanly.
    const Entity e2 = registry.CreateEntityWithBundle(Position{5.0f, 6.0f}, Velocity{7.0f, 8.0f});
    Check(registry.GetEntityLocation(e2).archetype == arch, "same component shape reuses archetype");
    Check(arch->GetChunkCount() == 1, "new entity re-allocates chunk in previously-pruned archetype");
    Check(registry.GetComponent<Position>(e2).x == 5.0f, "component readable after chunk re-allocation");
  }

  // Pooling / disabled preservation: chunks with deactivated entities are NOT pruned.
  {
    Registry registry;
    const Entity e = registry.CreateEntityWithBundle(Position{10.0f, 20.0f}, Velocity{30.0f, 40.0f});
    const Archetype* arch = registry.GetEntityLocation(e).archetype;

    // Deactivate the entity (simulating EntityPoolManager::Park).
    registry.Deactivate(e);
    Check(!registry.IsActive(e), "entity is deactivated");
    Check(arch->GetActiveCount() == 0, "active count is 0 in chunk");
    Check(arch->GetEntityCount() == 1, "entity count remains 1 in chunk");
    Check(arch->GetChunkCount() == 1, "chunk is NOT pruned while holding deactivated/pooled entities");
    Check(!arch->IsEmpty(), "archetype with deactivated entities is not empty");

    // Reactivate the entity (simulating EntityPoolManager::Spawn reuse).
    registry.Activate(e);
    Check(registry.IsActive(e), "entity reactivated successfully");
    Check(registry.GetComponent<Position>(e).x == 10.0f, "component data intact across deactivation");
    Check(arch->GetActiveCount() == 1, "active count restored to 1");

    // Blamming the deactivated entity removes it from the chunk and triggers pruning.
    registry.Deactivate(e);
    registry.BlamEntity(e);
    Check(arch->GetChunkCount() == 0, "chunk is pruned once all entities (including deactivated) are removed");
  }

  // Multi-chunk interior pruning and entity relocation:
  // When an interior chunk empties, the back chunk is moved into its slot and all its entities
  // are relocated in entity_locations_ without corruption.
  {
    Registry registry;
    const Entity sample = registry.CreateEntityWithBundle(Position{0.0f, 0.0f}, Velocity{0.0f, 0.0f});
    const Archetype* arch = registry.GetEntityLocation(sample).archetype;
    const size_t capacity = arch->GetChunkCapacity();

    // Fill chunk 0 and spill 5 entities into chunk 1.
    std::vector<Entity> chunk0Entities;
    chunk0Entities.reserve(capacity);
    chunk0Entities.push_back(sample);
    for (size_t i = 1; i < capacity; ++i) {
      chunk0Entities.push_back(registry.CreateEntityWithBundle(Position{static_cast<float>(i), 0.0f}, Velocity{}));
    }
    std::vector<Entity> chunk1Entities;
    chunk1Entities.reserve(5);
    for (size_t i = 0; i < 5; ++i) {
      chunk1Entities.push_back(
          registry.CreateEntityWithBundle(Position{100.0f + static_cast<float>(i), 0.0f}, Velocity{}));
    }

    Check(arch->GetChunkCount() == 2, "2 chunks allocated across capacity boundary");
    Check(arch->GetEntityCount() == capacity + 5, "total entities matches capacity + 5");

    // Destroy all entities in chunk 0.
    for (const Entity e : chunk0Entities) {
      registry.BlamEntity(e);
    }

    // Chunk 0 emptied, chunk 1 was moved to index 0, and chunk 1 was popped.
    Check(arch->GetChunkCount() == 1, "chunk count dropped from 2 to 1 after chunk 0 emptied");
    Check(arch->GetEntityCount() == 5, "remaining entity count is 5");

    // Verify all 5 entities from former chunk 1 are now valid at chunk 0 and have intact data.
    for (size_t i = 0; i < chunk1Entities.size(); ++i) {
      const Entity e = chunk1Entities[i];
      Check(registry.IsAlive(e), "relocated entity is alive");
      const auto loc = registry.GetEntityLocation(e);
      Check(loc.chunkIndex == 0, "relocated entity has chunkIndex == 0");
      Check(registry.GetComponent<Position>(e).x == 100.0f + static_cast<float>(i),
            "relocated entity components are intact");
    }

    // Query iterates the relocated entities properly.
    int seenCount = 0;
    const auto query = registry.CreateQuery<Position, Velocity>();
    query->ForEach([&](const Position& p, const Velocity&) {
      Check(p.x >= 100.0f, "query visits relocated entity in new chunk slot");
      ++seenCount;
    });
    Check(seenCount == 5, "query visits all 5 relocated entities");

    // Clean up remaining entities -> prunes last chunk.
    for (const Entity e : chunk1Entities) {
      registry.BlamEntity(e);
    }
    Check(arch->GetChunkCount() == 0, "final chunk pruned after all entities blammed");
  }

  // Intermediate archetype pruning: adding components sequentially does not leave empty chunks.
  {
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, Position{1.0f, 2.0f});
    const Archetype* posArch = registry.GetEntityLocation(e).archetype;
    Check(posArch->GetChunkCount() == 1, "intermediate {Position} archetype has 1 chunk");

    // Transition to {Position, Velocity} empties {Position}.
    registry.AddComponent(e, Velocity{3.0f, 4.0f});
    const Archetype* finalArch = registry.GetEntityLocation(e).archetype;
    Check(finalArch->GetChunkCount() == 1, "target {Position, Velocity} archetype has 1 chunk");
    Check(posArch->GetChunkCount() == 0, "intermediate {Position} chunk was pruned upon entity migration");

    registry.BlamEntity(e);
    Check(finalArch->GetChunkCount() == 0, "final archetype chunk pruned after blam");
  }

  // Internal component/tag entities registered on recycled slots (generation > 0) are never
  // misclassified as user entities by GetUserEntities / ClearUserEntities.
  {
    Registry registry;
    const Entity user = registry.CreateEntity();
    registry.BlamEntity(user);  // slot 0 now has generation == 1

    struct LateRegisteredComponent {
      int value = 7;
    };
    const Entity compEntity = registry.Component<LateRegisteredComponent>();
    Check(compEntity.GetGeneration() > 0, "late component entity reuses recycled slot with generation > 0");
    Check(registry.GetUserEntities().empty(), "internal component entity with gen > 0 is excluded from user entities");

    const Entity liveUser = registry.CreateEntityWithBundle(LateRegisteredComponent{42});
    Check(registry.GetUserEntities().size() == 1, "only actual user entity is listed in GetUserEntities");
    registry.ClearUserEntities();
    Check(!registry.IsAlive(liveUser), "ClearUserEntities destroys user entity");
    Check(registry.TryComponent<LateRegisteredComponent>().has_value(),
          "ClearUserEntities preserves internal component entity with gen > 0");

    // Double-blamming a stale handle in EntityManager does not corrupt free list or bump generation twice.
    EntityManager em;
    const Entity m1 = em.CreateEntity();
    em.BlamEntity(m1);
    const EntityGeneration genAfterFirstBlam = em.GetGeneration(m1.GetId());
    em.BlamEntity(m1);  // stale double-blam must be ignored
    Check(em.GetGeneration(m1.GetId()) == genAfterFirstBlam, "stale BlamEntity does not increment generation again");
    const Entity m2 = em.CreateEntity();
    const Entity m3 = em.CreateEntity();
    Check(m2.GetId() != m3.GetId(), "stale double-blam does not push duplicate baseId into free list");
  }

  // Oversized archetype combinations (>16KB) throw std::length_error instead of asserting or corrupting memory.
  {
    std::cout << "[oversized] Archetypes exceeding 16KB chunk capacity throw std::length_error\n";
    Registry registry;
    const Entity e = registry.CreateEntity();
    struct GiantA {
      char data[10000];
    };
    struct GiantB {
      char data[10000];
    };
    registry.AddComponent(e, GiantA{});
    bool caughtLengthError = false;
    try {
      registry.AddComponent(e, GiantB{});
    } catch (const std::length_error&) {
      caughtLengthError = true;
    }
    Check(caughtLengthError, "combining components exceeding 16KB throws std::length_error");
  }

  // CommandBuffer playback handles deferred ops on already-destroyed entities safely without throwing or corrupting
  // state.
  {
    std::cout << "[command_buffer] Deferred ops on stale/destroyed handles execute safely\n";
    Registry registry;
    const Entity live = registry.CreateEntity();
    const Entity dead = registry.CreateEntity();
    registry.BlamEntity(dead);

    CommandBuffer cmdBuffer;
    cmdBuffer.EmplaceBlam(live);
    cmdBuffer.EmplaceBlam(dead);                         // blam on dead entity
    cmdBuffer.AddComponent(dead, Position{5.0f, 5.0f});  // deferred add on dead entity
    cmdBuffer.RemoveComponent<Position>(dead);           // deferred remove on dead entity

    cmdBuffer.Playback(&registry);
    registry.Update(0.0f);

    Check(!registry.IsAlive(live), "live entity was blammed via CommandBuffer playback");
    Check(!registry.IsAlive(dead), "dead entity remains dead");
    registry.ValidateInvariants();
  }

  // Registry::ComputeMemoryStats verifies chunk layout, occupancy, and active partition calculations.
  {
    std::cout << "[memory_stats] ComputeMemoryStats reports chunk metrics and fill percentages\n";
    Registry registry;
    const auto emptyStats = registry.ComputeMemoryStats();
    Check(emptyStats.occupiedSlots == 0, "empty registry has 0 occupied slots");
    Check(emptyStats.totalChunks == 0, "empty registry has 0 chunks");
    Check(emptyStats.chunkArenaBytes == 0, "empty registry has 0 arena bytes");
    Check(emptyStats.chunkFillPct == 0.0, "empty registry has 0% fill");

    constexpr int kCount = 100;
    std::vector<Entity> entities;
    entities.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
      entities.push_back(registry.CreateEntityWithBundle(Position{1.0f, 2.0f}, Velocity{0.5f, 0.5f}));
    }

    const auto populatedStats = registry.ComputeMemoryStats();
    Check(populatedStats.archetypeCount >= 1, "has at least 1 archetype");
    Check(populatedStats.nonEmptyArchetypes >= 1, "has at least 1 non-empty archetype");
    Check(populatedStats.totalChunks >= 1, "has allocated chunks");
    Check(populatedStats.occupiedSlots == kCount, "occupied slots match entity count");
    Check(populatedStats.activeSlots == kCount, "active slots match entity count initially");
    Check(populatedStats.totalSlotCapacity >= kCount, "total slot capacity exceeds or matches entity count");
    Check(populatedStats.chunkArenaBytes == populatedStats.totalChunks * 16384, "arena bytes equals chunks * 16KB");
    Check(populatedStats.chunkFillPct > 0.0 && populatedStats.chunkFillPct <= 100.0, "chunk fill pct is valid");
    Check(populatedStats.byteUtilizationPct > 0.0 && populatedStats.byteUtilizationPct <= 100.0,
          "byte utilization pct is valid");

    // Deactivate half the entities
    for (int i = 0; i < kCount / 2; ++i) {
      registry.Deactivate(entities[static_cast<size_t>(i)]);
    }
    registry.ValidateInvariants();
    const auto deactivatedStats = registry.ComputeMemoryStats();
    Check(deactivatedStats.occupiedSlots == kCount, "occupied slots remain unchanged after deactivation");
    Check(deactivatedStats.activeSlots == kCount / 2, "active slots drop by half after deactivation");
    Check(deactivatedStats.activeFillPct < deactivatedStats.chunkFillPct,
          "active fill pct is strictly less than total chunk fill pct");
  }

  // QueueBlamEntity and QueueDespawnEntity deferred destruction
  {
    Registry registry;
    const Entity e1 = registry.CreateEntity();
    const Entity e2 = registry.CreateEntity();
    const Entity e3 = registry.CreateEntity();

    // Valid queueing + duplicate deduplication + invalid entity handling
    registry.QueueBlamEntity(e1);
    registry.QueueBlamEntity(e1);
    registry.QueueBlamEntity(Entity{999999});

    registry.QueueDespawnEntity(e2);
    registry.QueueDespawnEntity(e2);
    registry.QueueDespawnEntity(Entity{888888});

    Check(registry.IsAlive(e1), "e1 is alive before update");
    Check(registry.IsAlive(e2), "e2 is alive before update");
    Check(registry.IsAlive(e3), "e3 is alive before update");

    registry.Update(0.016f);
    registry.ValidateInvariants();

    Check(!registry.IsAlive(e1), "e1 was blammed during Update");
    Check(!registry.IsAlive(e2), "e2 was despawned during Update");
    Check(registry.IsAlive(e3), "e3 remains alive");
  }

  // Non-throwing component family IDs and TryGet / TryGetComponentPtr lookups.
  {
    struct NeverRegistered {
      int value = 0;
    };
    struct SingletonTag {
      int value = 0;
    };

    Registry registry;
    const Registry& constReg = registry;
    const Entity e = registry.CreateEntity();

    Check(noexcept(GetComponentFamily<Position>()), "GetComponentFamily<T> is noexcept");
    Check(noexcept(registry.TryComponent<Position>()), "Registry::TryComponent<T> is noexcept");
    Check(noexcept(registry.TryGet<SingletonTag>()), "Registry::TryGet<T> is noexcept");
    Check(noexcept(constReg.TryGet<SingletonTag>()), "const Registry::TryGet<T> is noexcept");
    Check(noexcept(registry.TryGetComponentPtr<Position>(e)), "Registry::TryGetComponentPtr<T> is noexcept");

    Check(GetComponentFamily<Position>() == GetComponentFamily<const Position>(),
          "GetComponentFamily strips top-level const");
    Check(GetComponentFamily<Position>() == GetComponentFamily<Position&>(), "GetComponentFamily strips lvalue ref");
    Check(GetComponentFamily<Position>() == GetComponentFamily<const Position&>(),
          "GetComponentFamily strips const lvalue ref");
    Check(GetComponentFamily<Position>() != GetComponentFamily<Velocity>(),
          "distinct component types receive distinct family IDs");

    Check(registry.TryGetComponentPtr<NeverRegistered>(e) == nullptr,
          "TryGetComponentPtr returns null for never-registered component");
    Check(registry.TryGetComponentPtr<Velocity>(e) == nullptr,
          "TryGetComponentPtr returns null when entity lacks component");

    registry.AddComponent(e, Position{4.0f, 5.0f});
    auto* posPtr = registry.TryGetComponentPtr<Position>(e);
    Check(posPtr != nullptr && posPtr->x == 4.0f && posPtr->y == 5.0f,
          "TryGetComponentPtr returns pointer to live component");
    if (posPtr != nullptr) {
      posPtr->x = 12.0f;
    }
    Check(registry.GetComponent<Position>(e).x == 12.0f, "mutating via TryGetComponentPtr updates stored component");

    registry.BlamEntity(e);
    registry.ValidateInvariants();
    Check(registry.TryGetComponentPtr<Position>(e) == nullptr,
          "TryGetComponentPtr returns null for destroyed stale entity");

    Check(constReg.TryGet<SingletonTag>() == nullptr, "TryGet returns null before Set");
    registry.Set<SingletonTag>(SingletonTag{77});
    const auto* tagPtr = constReg.TryGet<SingletonTag>();
    Check(tagPtr != nullptr && tagPtr->value == 77, "TryGet returns pointer to Set singleton");
    registry.ValidateInvariants();
  }

  // CreateEntityWithBundle perfect-forwarding semantics: lvalues copy directly into chunk slots
  // without mutating the source, and rvalues move directly without copies.
  {
    struct Counters {
      int copies = 0;
      int moves = 0;
    };
    struct ForwardingTracked {
      Counters* counters;
      std::string payload;

      ForwardingTracked(Counters* c, std::string p) : counters(c), payload(std::move(p)) {}
      ForwardingTracked(const ForwardingTracked& other) : counters(other.counters), payload(other.payload) {
        ++counters->copies;
      }
      ForwardingTracked(ForwardingTracked&& other) noexcept
          : counters(other.counters), payload(std::move(other.payload)) {
        ++counters->moves;
      }
      ForwardingTracked& operator=(const ForwardingTracked& other) {
        if (this != &other) {
          counters = other.counters;
          payload = other.payload;
          ++counters->copies;
        }
        return *this;
      }
      ForwardingTracked& operator=(ForwardingTracked&& other) noexcept {
        if (this != &other) {
          counters = other.counters;
          payload = std::move(other.payload);
          ++counters->moves;
        }
        return *this;
      }
      ~ForwardingTracked() = default;
    };

    struct MoveOnlyBundleComp {
      std::string payload;
      explicit MoveOnlyBundleComp(std::string p) : payload(std::move(p)) {}
      MoveOnlyBundleComp(const MoveOnlyBundleComp&) = delete;
      MoveOnlyBundleComp& operator=(const MoveOnlyBundleComp&) = delete;
      MoveOnlyBundleComp(MoveOnlyBundleComp&&) noexcept = default;
      MoveOnlyBundleComp& operator=(MoveOnlyBundleComp&&) noexcept = default;
      ~MoveOnlyBundleComp() = default;
    };

    Registry registry;
    Counters counters{};

    ForwardingTracked lval(&counters, "keep-lval");
    const Entity eLval = registry.CreateEntityWithBundle(lval);
    Check(lval.payload == "keep-lval", "CreateEntityWithBundle preserves non-const lvalue source");
    Check(registry.GetComponent<ForwardingTracked>(eLval).payload == "keep-lval",
          "CreateEntityWithBundle copies non-const lvalue payload");
    Check(counters.copies == 1 && counters.moves == 0,
          "CreateEntityWithBundle copies lvalue directly into chunk with zero moves");

    counters = {};
    const ForwardingTracked constLval(&counters, "keep-const");
    const Entity eConst = registry.CreateEntityWithBundle(constLval);
    Check(registry.GetComponent<ForwardingTracked>(eConst).payload == "keep-const",
          "CreateEntityWithBundle copies const lvalue payload");
    Check(counters.copies == 1 && counters.moves == 0,
          "CreateEntityWithBundle copies const lvalue directly into chunk with zero moves");

    counters = {};
    const Entity eRval =
        registry.CreateEntityWithBundle(ForwardingTracked(&counters, "move-rval"), MoveOnlyBundleComp("move-only"));
    Check(registry.GetComponent<ForwardingTracked>(eRval).payload == "move-rval",
          "CreateEntityWithBundle moves rvalue payload");
    Check(registry.GetComponent<MoveOnlyBundleComp>(eRval).payload == "move-only",
          "CreateEntityWithBundle moves move-only component");
    Check(counters.copies == 0 && counters.moves == 1,
          "CreateEntityWithBundle moves rvalue directly into chunk with zero copies and one move");
    registry.ValidateInvariants();
  }

  // Serial query and hierarchy callbacks accept inline mutable lambdas (prvalue non-const functors).
  {
    Registry registry;
    const Entity parent = registry.CreateEntityWithBundle(Position{1.0f, 2.0f});
    const Entity childA = registry.CreateEntityWithBundle(Position{3.0f, 4.0f});
    const Entity childB = registry.CreateEntityWithBundle(Position{5.0f, 6.0f});
    registry.SetParent(childA, parent);
    registry.SetParent(childB, parent);

    int forEachHits = 0;
    auto q = registry.CreateQuery<Position>();
    q->ForEach([&forEachHits, calls = 0](Entity, Position&) mutable {
      ++calls;
      forEachHits = calls;
    });
    Check(forEachHits == 3, "ComponentQuery::ForEach accepts inline mutable lambda");

    int chunkHits = 0;
    q->ForEachChunk([&chunkHits, total = 0](const size_t count, Position*) mutable {
      total += static_cast<int>(count);
      chunkHits = total;
    });
    Check(chunkHits == 3, "ComponentQuery::ForEachChunk accepts inline mutable lambda");

    int childHits = 0;
    registry.ForEachChild(parent, [&childHits, seen = 0](Entity) mutable {
      ++seen;
      childHits = seen;
    });
    Check(childHits == 2, "Registry::ForEachChild accepts inline mutable lambda");

    int rootHits = 0;
    registry.ForEachHierarchyRoot([&rootHits, seen = 0](Entity) mutable {
      ++seen;
      rootHits = seen;
    });
    Check(rootHits == 1, "Registry::ForEachHierarchyRoot accepts inline mutable lambda");
    registry.ValidateInvariants();
  }

  // Parallel threshold unification (Query == ArchetypeQuery == Registry == 8192),
  // per-system kParallelSerialThreshold trait, and ParallelForEachChunkIndexed parity.
  {
    Check(ComponentQuery<Position>::kDefaultSerialBelowEntities == 8192U,
          "ComponentQuery::kDefaultSerialBelowEntities unified to 8192");
    Check(
        ComponentQuery<Position>::kDefaultSerialBelowEntities == ArchetypeQuery<Position>::kDefaultSerialBelowEntities,
        "ComponentQuery and ArchetypeQuery share identical default serial cutoff");
    Check(Registry::kDefaultParallelSerialThreshold == 8192U, "Registry::kDefaultParallelSerialThreshold matches 8192");

    Check(Registry::DefaultParallelSerialThreshold<HighThresholdSystem>() == 32768U,
          "DefaultParallelSerialThreshold reads system kParallelSerialThreshold trait");
    Check(Registry::DefaultParallelSerialThreshold<DefaultThresholdSystem>() == 8192U,
          "DefaultParallelSerialThreshold falls back to 8192 when trait absent");

    Registry registry;
    constexpr size_t kEntityCount = 10000;
    for (size_t i = 0; i < kEntityCount; ++i) {
      static_cast<void>(registry.CreateEntityWithBundle(Position{static_cast<float>(i), 0.0f}));
    }

    std::atomic<size_t> visited{0};
    std::atomic<bool> offThread{false};
    HighThresholdSystem sys{std::this_thread::get_id(), &visited, &offThread};
    registry.RegisterParallelSystem<Position>(sys);

    struct ScopedForceSerial {
      bool prev;
      explicit ScopedForceSerial(const bool value) : prev(ThreadPool::IsForceSerial()) {
        ThreadPool::SetForceSerial(value);
      }
      ~ScopedForceSerial() { ThreadPool::SetForceSerial(prev); }
    } forceParallel(false);
    registry.Update(1.0f / 60.0f);
    Check(visited.load() == kEntityCount, "High-threshold parallel system visits all 10,000 entities");
    Check(!offThread.load(), "32,768 serial cutoff keeps 10,000 entities on calling thread");

    // Verify ParallelForEachChunkIndexed deterministic batch merge matches serial ForEach.
    auto q = registry.CreateQuery<Position>();
    std::vector<double> batchSums(ComponentQuery<Position>::kMaxParallelBatches, 0.0);
    std::vector<size_t> batchCounts(ComponentQuery<Position>::kMaxParallelBatches, 0U);
    const size_t numBatches = q->ParallelForEachChunkIndexed(
        [&](const size_t batchIdx, const size_t count, const Entity*, const Position* positions) {
          double localSum = 0.0;
          for (size_t i = 0; i < count; ++i) {
            localSum += static_cast<double>(positions[i].x);
          }
          batchSums[batchIdx] += localSum;
          batchCounts[batchIdx] += count;
        },
        /*serialBelowEntities=*/1U);
    Check(numBatches >= 1U && numBatches <= ComponentQuery<Position>::kMaxParallelBatches,
          "ParallelForEachChunkIndexed returns valid batch count");
    size_t mergedCount = 0;
    double mergedSum = 0.0;
    for (size_t b = 0; b < numBatches; ++b) {
      mergedCount += batchCounts[b];
      mergedSum += batchSums[b];
    }
    double serialSum = 0.0;
    q->ForEach([&](const Position& p) { serialSum += static_cast<double>(p.x); });
    Check(mergedCount == kEntityCount, "ParallelForEachChunkIndexed visits exact entity count");
    Check(mergedSum == serialSum, "ParallelForEachChunkIndexed batch sum matches serial ForEach");
    registry.ValidateInvariants();
  }

  return octarine::test::Result();
}
