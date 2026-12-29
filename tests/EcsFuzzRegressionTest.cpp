#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "Components/PositionComponent.h"
#include "ECS/CommandBuffer.h"
#include "ECS/EntityPool.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "ECS/StateInspector.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

struct PodA {
  int value = 0;
};

struct PodB {
  int value = 0;
};

struct TagA {};

struct MoveOnlyTracked {
  static constexpr uint64_t kLiveMagic = 0x1122334455667788ULL;
  static constexpr uint64_t kMovedMagic = 0x8877665544332211ULL;
  static constexpr uint64_t kDeadMagic = 0xDEADDEADDEADDEADULL;

  static inline int64_t live_count = 0;
  static inline int64_t lifetime_violations = 0;

  uint64_t magic = kLiveMagic;
  std::unique_ptr<int> ptr;
  bool owns = false;

  explicit MoveOnlyTracked(const int v = 0) : magic(kLiveMagic), ptr(std::make_unique<int>(v)), owns(true) {
    ++live_count;
  }
  MoveOnlyTracked(const MoveOnlyTracked&) = delete;
  MoveOnlyTracked& operator=(const MoveOnlyTracked&) = delete;

  MoveOnlyTracked(MoveOnlyTracked&& other) noexcept : magic(kLiveMagic), ptr(std::move(other.ptr)), owns(other.owns) {
    if (other.magic != kLiveMagic) ++lifetime_violations;
    other.magic = kMovedMagic;
    other.owns = false;
  }

  MoveOnlyTracked& operator=(MoveOnlyTracked&& other) noexcept {
    if (this == &other) return *this;
    if (other.magic != kLiveMagic) ++lifetime_violations;
    if (magic != kLiveMagic && magic != kMovedMagic) ++lifetime_violations;
    if (owns) --live_count;
    ptr = std::move(other.ptr);
    owns = other.owns;
    magic = kLiveMagic;
    other.magic = kMovedMagic;
    other.owns = false;
    return *this;
  }

  ~MoveOnlyTracked() {
    if (magic == kLiveMagic) {
      if (owns) --live_count;
      magic = kDeadMagic;
    } else if (magic == kMovedMagic) {
      magic = kDeadMagic;
    } else {
      ++lifetime_violations;
    }
  }
};

void TestMoveOnlyComponentAddAndBundle() {
  MoveOnlyTracked::live_count = 0;
  {
    Registry reg;
    const Entity e1 = reg.CreateEntity();
    reg.AddComponent(e1, MoveOnlyTracked(42));
    Check(reg.HasComponent<MoveOnlyTracked>(e1), "MoveOnlyTracked attached via AddComponent");
    CheckEq(*reg.GetComponent<MoveOnlyTracked>(e1).ptr, 42, "MoveOnlyTracked payload preserved");
    reg.AddComponent(e1, MoveOnlyTracked(99));  // overwrite
    CheckEq(*reg.GetComponent<MoveOnlyTracked>(e1).ptr, 99, "MoveOnlyTracked overwrite preserved");

    const Entity e2 = reg.CreateEntityWithBundle(PodA{7}, MoveOnlyTracked(123));
    Check(reg.HasComponent<MoveOnlyTracked>(e2), "MoveOnlyTracked attached via CreateEntityWithBundle");
    CheckEq(*reg.GetComponent<MoveOnlyTracked>(e2).ptr, 123, "MoveOnlyTracked bundle payload preserved");
    CheckEq(MoveOnlyTracked::live_count, 2, "two live MoveOnlyTracked instances before blam");

    reg.BlamEntity(e1);
    reg.BlamEntity(e2);
    CheckEq(MoveOnlyTracked::live_count, 0, "all MoveOnlyTracked instances destroyed after blam");
  }
  CheckEq(MoveOnlyTracked::live_count, 0, "zero MoveOnlyTracked leaks after Registry teardown");
}

// Bug 1: TransitionAddComponent / TransitionRemoveComponent silently activated deactivated entities.
void TestInactiveEntityPreservedAcrossTransitions() {
  Registry reg;
  const Entity e = reg.CreateEntityWithBundle(PodA{10});
  reg.Deactivate(e);
  Check(!reg.IsActive(e), "entity starts inactive after Deactivate");

  reg.AddComponent(e, PodB{20});
  Check(!reg.IsActive(e), "AddComponent on inactive entity must keep it inactive");
  CheckEq(reg.GetComponent<PodA>(e).value, 10, "PodA preserved after inactive AddComponent");
  CheckEq(reg.GetComponent<PodB>(e).value, 20, "PodB stored after inactive AddComponent");

  reg.AddTag<TagA>(e);
  Check(!reg.IsActive(e), "AddTag on inactive entity must keep it inactive");

  reg.RemoveComponent<PodB>(e);
  Check(!reg.IsActive(e), "RemoveComponent on inactive entity must keep it inactive");

  reg.RemoveTag<TagA>(e);
  Check(!reg.IsActive(e), "RemoveTag on inactive entity must keep it inactive");

  reg.ValidateInvariants();
}

// Bug 2: Archetype / Chunk destructor did not invoke non-trivial component destructors on teardown.
void TestRegistryDestructionDestroysNonTrivialComponents() {
  MoveOnlyTracked::live_count = 0;
  {
    Registry reg;
    const Entity activeEnt = reg.CreateEntityWithBundle(PodA{1}, MoveOnlyTracked(100));
    const Entity inactiveEnt = reg.CreateEntityWithBundle(PodA{2}, MoveOnlyTracked(200));
    reg.Deactivate(inactiveEnt);
    (void)activeEnt;
    CheckEq(MoveOnlyTracked::live_count, 2, "two live non-trivial components before Registry destruction");
  }
  CheckEq(MoveOnlyTracked::live_count, 0, "Registry destruction destroys all live active and inactive components");
}

// Bug 3: GetEntityLocation ignored entity generation and returned recycled entity's live slot.
void TestGetEntityLocationRejectsStaleHandleAfterRecycle() {
  Registry reg;
  const Entity first = reg.CreateEntityWithBundle(PodA{1});
  const uint32_t baseSlot = first.GetId();
  reg.BlamEntity(first);

  const Entity recycled = reg.CreateEntityWithBundle(PodA{2});
  CheckEq(recycled.GetId(), baseSlot, "second entity recycled base slot");
  Check(recycled.id != first.id, "recycled entity has incremented generation");

  const EntityLocation staleLoc = reg.GetEntityLocation(first);
  Check(staleLoc.archetype == nullptr, "GetEntityLocation returns null archetype for stale handle after recycle");
  const EntityLocation liveLoc = reg.GetEntityLocation(recycled);
  Check(liveLoc.archetype != nullptr, "GetEntityLocation returns valid archetype for live recycled handle");
}

// Bug 4: EntityPoolManager::Spawn threw on mutated parked entities, double-park duplicated free-list
// entries, and despawning a PoolableTag entity with an unregistered archetype leaked it instead of blamming.
void TestEntityPoolSafetyOnMutationAndDoublePark() {
  Registry reg;
  auto& pool = reg.Set<EntityPoolManager>(EntityPoolManager{});
  const ArchetypeID poolId = pool.RegisterPool<PodA>(reg, [](Registry& r) {
    const Entity e = r.CreateEntityWithBundle(PodA{7});
    r.AddTag<PoolableTag>(e);
    return e;
  });

  // Case A: Mutating a parked entity away from pool archetype must not crash Spawn.
  const Entity first = pool.Spawn(reg, poolId);
  reg.QueueDespawnEntity(first);
  reg.Update(1.0f / 60.0f);
  Check(!reg.IsActive(first), "pooled entity is parked after despawn Update");

  reg.RemoveComponent<PodA>(first);  // Archetype diverged from poolId while parked
  bool threw = false;
  Entity replacement{kInvalidEntityID};
  try {
    replacement = pool.Spawn(reg, poolId);
  } catch (...) {
    threw = true;
  }
  Check(!threw, "EntityPoolManager::Spawn skips mutated parked entity without throwing");
  Check(reg.IsAlive(replacement) && reg.IsActive(replacement) && reg.HasComponent<PodA>(replacement),
        "replacement spawned entity is alive, active, and has pool components");
  Check(replacement != first, "mutated entity was not handed out by Spawn");

  // Case B: Double-parking an already-parked entity must not duplicate it in the free list.
  pool.Park(reg, replacement);
  pool.Park(reg, replacement);
  const Entity reuse1 = pool.Spawn(reg, poolId);
  const Entity reuse2 = pool.Spawn(reg, poolId);
  Check(reuse1 == replacement, "first Spawn reuses parked entity");
  Check(reuse2 != reuse1, "second Spawn does not hand out already-active entity again");

  // Case C: Despawning a PoolableTag entity whose archetype has no registered pool must blam it.
  const Entity unpooled = reg.CreateEntityWithBundle(PodB{5});
  reg.AddTag<PoolableTag>(unpooled);
  reg.QueueDespawnEntity(unpooled);
  reg.Update(1.0f / 60.0f);
  Check(!reg.IsAlive(unpooled), "unregistered PoolableTag archetype is blammed on despawn");

  reg.ValidateInvariants();
}

// Bug 5: Registry::AddComponent called TransitionAddComponent which called PromoteToActive -> Chunk::Swap
// BEFORE placement-new constructed the newly added component T. When the target chunk contained a deactivated
// entity, Chunk::Swap swapped an uninitialized slot with the live inactive entity's component (UB / corruption / leak).
void TestAddComponentWithInactiveSiblingInTargetChunk() {
  MoveOnlyTracked::live_count = 0;
  MoveOnlyTracked::lifetime_violations = 0;
  {
    Registry reg;
    const Entity parked = reg.CreateEntityWithBundle(PodA{1}, MoveOnlyTracked(100));
    const Entity temp = reg.CreateEntityWithBundle(PodA{99}, MoveOnlyTracked(999));
    reg.BlamEntity(temp);  // Slot 1 now holds destroyed bytes (kDeadMagic), not fresh zeroed memory.
    reg.Deactivate(parked);
    Check(!reg.IsActive(parked), "parked entity is inactive in target archetype");

    const Entity active = reg.CreateEntityWithBundle(PodA{2});
    Check(reg.IsActive(active), "second entity is active");

    // Transitions `active` into {PodA, MoveOnlyTracked} whose chunk 0 has `parked` at slot 0.
    // PromoteToActive swaps slot 1 with slot 0; must only happen AFTER MoveOnlyTracked(200) is constructed.
    reg.AddComponent(active, MoveOnlyTracked(200));

    CheckEq(MoveOnlyTracked::lifetime_violations, 0, "zero C++ object lifetime violations during AddComponent swap");
    Check(reg.IsActive(active), "transitioned entity remains active");
    Check(!reg.IsActive(parked), "parked sibling remains inactive");
    CheckEq(reg.GetComponent<PodA>(active).value, 2, "active PodA intact");
    CheckEq(reg.GetComponent<PodA>(parked).value, 1, "parked PodA intact");
    Check(reg.GetComponent<MoveOnlyTracked>(active).owns && *reg.GetComponent<MoveOnlyTracked>(active).ptr == 200,
          "active MoveOnlyTracked intact");
    Check(reg.GetComponent<MoveOnlyTracked>(parked).owns && *reg.GetComponent<MoveOnlyTracked>(parked).ptr == 100,
          "parked MoveOnlyTracked intact after boundary swap");
    CheckEq(MoveOnlyTracked::live_count, 2, "exactly 2 live MoveOnlyTracked instances");
    reg.ValidateInvariants();
  }
  CheckEq(MoveOnlyTracked::live_count, 0, "zero leaks after Registry teardown");
  CheckEq(MoveOnlyTracked::lifetime_violations, 0, "zero lifetime violations through teardown");
}

// Bug 6: StateInspector::Quantize cast non-finite / huge floats directly to int64_t (UBSan float-cast-overflow).
void TestStateInspectorQuantizeExtremeFloats() {
  Registry reg;
  const Entity e1 = reg.CreateEntityWithBundle(
      PositionComponent{{std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}});
  const Entity e2 = reg.CreateEntityWithBundle(PositionComponent{{std::numeric_limits<float>::quiet_NaN(), 1e30f}});
  const Entity e3 = reg.CreateEntityWithBundle(PositionComponent{{-1e30f, std::numeric_limits<float>::max()}});
  (void)e1;
  (void)e2;
  (void)e3;

  const uint64_t h1 = octarine::inspect::StateInspector::ComputeStateHash(reg);
  const uint64_t h2 = octarine::inspect::StateInspector::ComputeStateHash(reg);
  CheckEq(h1, h2, "ComputeStateHash is deterministic on non-finite and extreme floats");

  const std::string c1 = octarine::inspect::StateInspector::DumpCanonicalState(reg);
  const std::string c2 = octarine::inspect::StateInspector::DumpCanonicalState(reg);
  CheckEq(c1, c2, "DumpCanonicalState is deterministic on non-finite and extreme floats");

  const std::string d1 = octarine::inspect::StateInspector::DumpEntity(reg, e1);
  Check(!d1.empty(), "DumpEntity succeeds on non-finite PositionComponent");
}

// Bug 7: Registry::RemovePair and HasPair ignored entity generation, letting a stale dead target handle
// match or delete a live pair belonging to a recycled entity occupying the same base slot.
void TestPairsRejectStaleHandlesAfterRecycle() {
  Registry reg;
  const Entity rel = reg.TagId("rel_test");
  const Entity author = reg.CreateEntity();
  const Entity target1 = reg.CreateEntity();
  const uint32_t baseSlot = target1.GetId();

  reg.AddPair(author, rel, target1);
  Check(reg.HasPair(author, rel, target1), "pair exists for target1");
  reg.BlamEntity(target1);
  Check(!reg.HasPair(author, rel, target1), "pair cleaned up after target1 blam");

  const Entity target2 = reg.CreateEntity();
  CheckEq(target2.GetId(), baseSlot, "target2 recycled target1 base slot");
  Check(target2.id != target1.id, "target2 has incremented generation");

  reg.AddPair(author, rel, target2);
  Check(reg.HasPair(author, rel, target2), "pair exists for live target2");
  Check(!reg.HasPair(author, rel, target1), "HasPair rejects stale target1 handle after slot recycle");

  reg.RemovePair(author, rel, target1);  // Must NOT delete author's live pair to target2!
  Check(reg.HasPair(author, rel, target2), "RemovePair with stale target1 preserves live pair to target2");

  // Also test user-entity relationship blam + recycle cleanup.
  const Entity userRel1 = reg.CreateEntity();
  const uint32_t relSlot = userRel1.GetId();
  reg.AddPair(author, userRel1, target2);
  Check(reg.HasPair(author, userRel1, target2), "user-entity relationship pair added");
  reg.BlamEntity(userRel1);
  const Entity userRel2 = reg.CreateEntity();
  CheckEq(userRel2.GetId(), relSlot, "userRel2 recycled userRel1 base slot");
  Check(!reg.HasPair(author, userRel1, target2), "HasPair rejects stale relationship handle");
  Check(!reg.HasPair(author, userRel2, target2), "recycled relationship entity does not inherit old pair");
}

}  // namespace

OCTARINE_TEST_SUITE(EcsFuzzRegressionTest) {
  TestMoveOnlyComponentAddAndBundle();
  TestInactiveEntityPreservedAcrossTransitions();
  TestRegistryDestructionDestroysNonTrivialComponents();
  TestGetEntityLocationRejectsStaleHandleAfterRecycle();
  TestEntityPoolSafetyOnMutationAndDoublePark();
  TestAddComponentWithInactiveSiblingInTargetChunk();
  TestStateInspectorQuantizeExtremeFloats();
  TestPairsRejectStaleHandlesAfterRecycle();
  return octarine::test::ReportSummary("EcsFuzzRegressionTest");
}
