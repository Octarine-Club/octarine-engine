#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/CapsuleColliderComponent.h"
#include "Components/CircleColliderComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/LifetimeComponent.h"
#include "Components/LineColliderComponent.h"
#include "Components/NameComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/TriangleColliderComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "ECS/CommandBuffer.h"
#include "ECS/EntityPool.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "ECS/StateInspector.h"
#include "General/Logger.h"

namespace {

[[noreturn]] void FuzzFail(const char* msg) {
  std::fprintf(stderr, "FUZZ_ECS INVARIANT FAILURE: %s\n", msg);
  std::abort();
}

void FuzzAssert(const bool cond, const char* msg) {
  if (!cond) {
    FuzzFail(msg);
  }
}

// -----------------------------------------------------------------------------
// Test component types: POD, over-aligned (alignas(64)), move-only tracked,
// copyable non-trivial tracked, empty tags, plus real Position/Name components.
// -----------------------------------------------------------------------------

struct FuzzPod {
  int32_t x = 0;
  int32_t y = 0;
  uint32_t seq = 0;
  bool operator==(const FuzzPod&) const = default;
};

// 512 bytes, 64-byte aligned: ~31 entities per 16KB chunk to force multi-chunk
// splits, interior chunk pruning, and over-aligned SoA verification.
struct alignas(64) FuzzAligned64 {
  std::array<uint64_t, 64> words{};

  static FuzzAligned64 FromSeed(const uint64_t seed) {
    FuzzAligned64 out{};
    for (size_t i = 0; i < out.words.size(); ++i) {
      out.words[i] = seed ^ (static_cast<uint64_t>(i) * 0x9E3779B97F4A7C15ULL);
    }
    return out;
  }

  bool operator==(const FuzzAligned64&) const = default;
};

struct FuzzMoveOnly {
  static constexpr uint64_t kLiveMagic = 0x1122334455667788ULL;
  static constexpr uint64_t kMovedMagic = 0x8877665544332211ULL;
  static constexpr uint64_t kDeadMagic = 0xDEADDEADDEADDEADULL;

  static inline int64_t live_count = 0;

  uint64_t magic = kLiveMagic;
  std::unique_ptr<int64_t> ptr;
  std::string label;

  FuzzMoveOnly() : magic(kLiveMagic), ptr(std::make_unique<int64_t>(0)) { ++live_count; }

  FuzzMoveOnly(const int64_t v, std::string lbl)
      : magic(kLiveMagic), ptr(std::make_unique<int64_t>(v)), label(std::move(lbl)) {
    ++live_count;
  }

  FuzzMoveOnly(const FuzzMoveOnly&) = delete;
  FuzzMoveOnly& operator=(const FuzzMoveOnly&) = delete;

  FuzzMoveOnly(FuzzMoveOnly&& other) noexcept
      : magic(kLiveMagic), ptr(std::move(other.ptr)), label(std::move(other.label)) {
    FuzzAssert(other.magic == kLiveMagic, "FuzzMoveOnly move-construct from non-live object");
    other.magic = kMovedMagic;
  }

  FuzzMoveOnly& operator=(FuzzMoveOnly&& other) noexcept {
    if (this == &other) return *this;
    FuzzAssert(other.magic == kLiveMagic, "FuzzMoveOnly move-assign from non-live object");
    FuzzAssert(magic == kLiveMagic || magic == kMovedMagic, "FuzzMoveOnly move-assign to destroyed/corrupt object");
    if (magic == kLiveMagic) {
      --live_count;
    }
    ptr = std::move(other.ptr);
    label = std::move(other.label);
    magic = kLiveMagic;
    other.magic = kMovedMagic;
    return *this;
  }

  ~FuzzMoveOnly() {
    if (magic == kLiveMagic) {
      --live_count;
      magic = kDeadMagic;
    } else if (magic == kMovedMagic) {
      magic = kDeadMagic;
    } else {
      FuzzFail("FuzzMoveOnly double-destroy or uninitialized memory");
    }
  }

  [[nodiscard]] int64_t Value() const {
    FuzzAssert(magic == kLiveMagic && ptr != nullptr, "FuzzMoveOnly read on non-live object");
    return *ptr;
  }
};

struct FuzzTrackedStr {
  static constexpr uint64_t kLiveMagic = 0x2233445566778899ULL;
  static constexpr uint64_t kMovedMagic = 0x9988776655443322ULL;
  static constexpr uint64_t kDeadMagic = 0xBEEFBEEFBEEFBEEFULL;

  static inline int64_t live_count = 0;

  uint64_t magic = kLiveMagic;
  std::string text;

  FuzzTrackedStr() : magic(kLiveMagic) { ++live_count; }
  explicit FuzzTrackedStr(std::string t) : magic(kLiveMagic), text(std::move(t)) { ++live_count; }

  FuzzTrackedStr(const FuzzTrackedStr& other) : magic(kLiveMagic), text(other.text) {
    FuzzAssert(other.magic == kLiveMagic, "FuzzTrackedStr copy-construct from non-live object");
    ++live_count;
  }

  FuzzTrackedStr& operator=(const FuzzTrackedStr& other) {
    if (this == &other) return *this;
    FuzzAssert(other.magic == kLiveMagic, "FuzzTrackedStr copy-assign from non-live object");
    FuzzAssert(magic == kLiveMagic || magic == kMovedMagic, "FuzzTrackedStr copy-assign to corrupt object");
    if (magic == kMovedMagic) {
      ++live_count;
    }
    magic = kLiveMagic;
    text = other.text;
    return *this;
  }

  FuzzTrackedStr(FuzzTrackedStr&& other) noexcept : magic(kLiveMagic), text(std::move(other.text)) {
    FuzzAssert(other.magic == kLiveMagic, "FuzzTrackedStr move-construct from non-live object");
    other.magic = kMovedMagic;
  }

  FuzzTrackedStr& operator=(FuzzTrackedStr&& other) noexcept {
    if (this == &other) return *this;
    FuzzAssert(other.magic == kLiveMagic, "FuzzTrackedStr move-assign from non-live object");
    FuzzAssert(magic == kLiveMagic || magic == kMovedMagic, "FuzzTrackedStr move-assign to corrupt object");
    if (magic == kLiveMagic) {
      --live_count;
    }
    magic = kLiveMagic;
    text = std::move(other.text);
    other.magic = kMovedMagic;
    return *this;
  }

  ~FuzzTrackedStr() {
    if (magic == kLiveMagic) {
      --live_count;
      magic = kDeadMagic;
    } else if (magic == kMovedMagic) {
      magic = kDeadMagic;
    } else {
      FuzzFail("FuzzTrackedStr double-destroy or uninitialized memory");
    }
  }
};

struct FuzzTagA {};
struct FuzzTagB {};

// -----------------------------------------------------------------------------
// Reference Oracle Model
// -----------------------------------------------------------------------------

struct ModelMoveOnly {
  int64_t val = 0;
  std::string label;
  bool operator==(const ModelMoveOnly&) const = default;
};

struct ModelEntity {
  bool alive = true;
  bool active = true;
  std::optional<FuzzPod> pod;
  std::optional<uint64_t> aligned_seed;
  std::optional<ModelMoveOnly> move_only;
  std::optional<std::string> tracked_str;
  std::optional<PositionComponent> pos;
  std::optional<std::string> name;
  bool tag_a = false;
  bool tag_b = false;
  bool tag_poolable = false;
  bool stag_0 = false;
  bool stag_1 = false;
  std::optional<EntityID> parent;
  std::vector<EntityID> children;
  std::set<std::pair<EntityID, EntityID>> pairs;  // (rel.id, target.id)
};

struct Oracle {
  std::unordered_map<EntityID, ModelEntity> entities;
  std::vector<Entity> live_list;
  std::vector<Entity> dead_list;

  // Pending end-of-Update queues matching Registry::QueueBlamEntity / QueueDespawnEntity.
  std::vector<Entity> pending_blams;
  std::unordered_set<EntityID> pending_blam_set;
  std::vector<Entity> pending_despawns;
  std::unordered_set<EntityID> pending_despawn_set;

  // EntityPoolManager mirror.
  bool pool_registered = false;
  ArchetypeID pool_id = 0;
  std::vector<Entity> pool_free_list;

  // Internal relationship entities for AddPair/RemovePair.
  Entity rel_tag_0{kInvalidEntityID};
  Entity rel_tag_1{kInvalidEntityID};
  Entity child_of_rel{kInvalidEntityID};

  static constexpr size_t kMaxDeadHistory = 128;

  [[nodiscard]] bool IsAlive(const Entity e) const {
    const auto it = entities.find(e.id);
    return it != entities.end() && it->second.alive;
  }

  void AddLive(const Entity e, ModelEntity model = ModelEntity{}) {
    model.alive = true;
    entities[e.id] = std::move(model);
    live_list.push_back(e);
  }

  void RecordDead(const Entity e) {
    if (dead_list.size() >= kMaxDeadHistory) {
      dead_list[e.GetId() % kMaxDeadHistory] = e;
    } else {
      dead_list.push_back(e);
    }
  }

  [[nodiscard]] bool WouldCycle(const Entity child, const Entity parent) const {
    if (child.id == parent.id) return true;
    EntityID cur = parent.id;
    size_t guard = 0;
    const size_t maxSteps = entities.size() + 2;
    while (guard++ <= maxSteps) {
      const auto it = entities.find(cur);
      if (it == entities.end() || !it->second.parent.has_value()) return false;
      if (*it->second.parent == child.id) return true;
      cur = *it->second.parent;
    }
    return true;
  }

  void DetachFromParent(const Entity child) {
    auto it = entities.find(child.id);
    if (it == entities.end() || !it->second.parent.has_value()) return;
    const EntityID pid = *it->second.parent;
    if (auto pit = entities.find(pid); pit != entities.end()) {
      std::erase(pit->second.children, child.id);
    }
    it->second.parent.reset();
  }

  void SetParent(const Entity child, const Entity parent) {
    if (!IsAlive(child) || !IsAlive(parent)) return;
    if (WouldCycle(child, parent)) return;
    auto& cm = entities[child.id];
    if (cm.parent.has_value()) {
      const EntityID oldPid = *cm.parent;
      if (auto pit = entities.find(oldPid); pit != entities.end()) {
        std::erase(pit->second.children, child.id);
      }
      if (child_of_rel.id != kInvalidEntityID) {
        cm.pairs.erase({child_of_rel.id, oldPid});
      }
    }
    cm.parent = parent.id;
    auto& kids = entities[parent.id].children;
    if (std::ranges::find(kids, child.id) == kids.end()) {
      kids.push_back(child.id);
    }
    if (child_of_rel.id != kInvalidEntityID) {
      cm.pairs.insert({child_of_rel.id, parent.id});
    }
  }

  void ReorderChildren(const Entity parent, const std::vector<Entity>& ordered) {
    auto it = entities.find(parent.id);
    if (it == entities.end() || !it->second.alive || ordered.empty()) return;
    auto& existing = it->second.children;
    if (existing.size() <= 1) return;
    std::vector<EntityID> reordered;
    reordered.reserve(existing.size());
    for (const Entity c : ordered) {
      const bool belongs = std::ranges::find(existing, c.id) != existing.end();
      const bool dup = std::ranges::find(reordered, c.id) != reordered.end();
      if (belongs && !dup) reordered.push_back(c.id);
    }
    for (const EntityID id : existing) {
      if (std::ranges::find(reordered, id) == reordered.end()) {
        reordered.push_back(id);
      }
    }
    existing = std::move(reordered);
  }

  void CleanupPairsInvolving(const Entity deadEntity) {
    if (auto it = entities.find(deadEntity.id); it != entities.end()) {
      it->second.pairs.clear();
    }
    // Remove pairs targeting or using deadEntity as relationship (matches CleanupTargetedPairs +
    // CleanupRelationshipPairs).
    for (auto& [eid, model] : entities) {
      if (!model.alive) continue;
      for (auto pit = model.pairs.begin(); pit != model.pairs.end();) {
        if (Entity(pit->second).GetId() == deadEntity.GetId() || Entity(pit->first).GetId() == deadEntity.GetId()) {
          pit = model.pairs.erase(pit);
        } else {
          ++pit;
        }
      }
    }
  }

  void BlamEntity(const Entity root) {
    if (!IsAlive(root)) return;
    DetachFromParent(root);

    std::vector<EntityID> subtree;
    std::vector<EntityID> stack{root.id};
    while (!stack.empty()) {
      const EntityID cur = stack.back();
      stack.pop_back();
      subtree.push_back(cur);
      auto it = entities.find(cur);
      if (it == entities.end()) continue;
      for (const EntityID cid : it->second.children) {
        if (auto cit = entities.find(cid); cit != entities.end()) {
          cit->second.parent.reset();
        }
        stack.push_back(cid);
      }
      it->second.children.clear();
    }

    for (auto rit = subtree.rbegin(); rit != subtree.rend(); ++rit) {
      const Entity node(*rit);
      auto it = entities.find(node.id);
      if (it == entities.end() || !it->second.alive) continue;
      it->second = ModelEntity{};
      it->second.alive = false;
      it->second.active = false;
      pending_blam_set.erase(node.id);
      pending_despawn_set.erase(node.id);
      std::erase(live_list, node);
      RecordDead(node);
      CleanupPairsInvolving(node);
    }
  }

  void DetachForPool(const Entity e) {
    if (!IsAlive(e)) return;
    DetachFromParent(e);
    auto& m = entities[e.id];
    for (const EntityID cid : m.children) {
      if (auto cit = entities.find(cid); cit != entities.end()) {
        cit->second.parent.reset();
      }
    }
    m.children.clear();
    CleanupPairsInvolving(e);
  }

  void QueueBlam(const Entity e) {
    if (!IsAlive(e)) return;
    if (pending_blam_set.insert(e.id).second) {
      pending_blams.push_back(e);
    }
  }

  void QueueDespawn(const Entity e) {
    if (!IsAlive(e)) return;
    if (pending_despawn_set.insert(e.id).second) {
      pending_despawns.push_back(e);
    }
  }

  [[nodiscard]] static bool IsPoolShape(const ModelEntity& m) {
    return m.pod.has_value() && m.tag_poolable && !m.aligned_seed.has_value() && !m.move_only.has_value() &&
           !m.tracked_str.has_value() && !m.pos.has_value() && !m.name.has_value() && !m.tag_a && !m.tag_b &&
           !m.stag_0 && !m.stag_1;
  }

  void FlushPending() {
    auto blams = std::move(pending_blams);
    auto despawns = std::move(pending_despawns);
    pending_blams.clear();
    pending_despawns.clear();
    pending_blam_set.clear();
    pending_despawn_set.clear();

    for (const Entity e : blams) {
      if (IsAlive(e)) {
        BlamEntity(e);
      }
    }
    for (const Entity e : despawns) {
      if (!IsAlive(e)) continue;
      auto& m = entities[e.id];
      if (pool_registered && IsPoolShape(m)) {
        if (m.active) {
          DetachForPool(e);
          m.active = false;
          pool_free_list.push_back(e);
        }
      } else {
        BlamEntity(e);
      }
    }
  }

  void ClearAll() {
    pending_blams.clear();
    pending_blam_set.clear();
    pending_despawns.clear();
    pending_despawn_set.clear();
    auto snapshot = live_list;
    for (const Entity e : snapshot) {
      if (IsAlive(e)) {
        BlamEntity(e);
      }
    }
  }

  [[nodiscard]] size_t CountMoveOnly() const {
    size_t n = 0;
    for (const Entity e : live_list) {
      const auto it = entities.find(e.id);
      if (it != entities.end() && it->second.alive && it->second.move_only.has_value()) ++n;
    }
    return n;
  }

  [[nodiscard]] size_t CountTrackedStr() const {
    size_t n = 0;
    for (const Entity e : live_list) {
      const auto it = entities.find(e.id);
      if (it != entities.end() && it->second.alive && it->second.tracked_str.has_value()) ++n;
    }
    return n;
  }

  [[nodiscard]] size_t CountActive() const {
    size_t n = 0;
    for (const Entity e : live_list) {
      const auto it = entities.find(e.id);
      if (it != entities.end() && it->second.alive && it->second.active) ++n;
    }
    return n;
  }
};

// -----------------------------------------------------------------------------
// Invariant Verifier
// -----------------------------------------------------------------------------

void VerifyAllInvariants(Registry& registry, const Oracle& oracle, ComponentQuery<FuzzPod>& qPod,
                         ComponentQuery<FuzzPod, Opt<FuzzAligned64>>& qPodOptAlignedNoB,
                         ComponentQuery<FuzzMoveOnly>& qMoveInactiveWithA) {
  // 1. Built-in structural invariant check.
  registry.ValidateInvariants();

  // 2. Exact user entity count and set equality.
  FuzzAssert(registry.GetUserEntityCount() == oracle.live_list.size(),
             "GetUserEntityCount disagrees with oracle live count");
  const auto regUsers = registry.GetUserEntities();
  FuzzAssert(regUsers.size() == oracle.live_list.size(), "GetUserEntities size disagrees with oracle");
  std::unordered_set<EntityID> seenUsers;
  seenUsers.reserve(regUsers.size());
  for (const Entity e : regUsers) {
    FuzzAssert(seenUsers.insert(e.id).second, "Duplicate entity in GetUserEntities");
    FuzzAssert(oracle.IsAlive(e), "GetUserEntities returned entity not alive in oracle");
  }

  // 3. Per-live-entity liveness, active state, component presence/payloads, alignment, tags, hierarchy, pairs.
  for (const Entity e : oracle.live_list) {
    const auto& m = oracle.entities.at(e.id);
    FuzzAssert(m.alive, "Oracle live_list contains dead entity");
    FuzzAssert(registry.IsAlive(e), "Live entity reported dead by Registry::IsAlive");
    FuzzAssert(registry.IsActive(e) == m.active, "Registry::IsActive disagrees with oracle");

    // FuzzPod
    FuzzAssert(registry.HasComponent<FuzzPod>(e) == m.pod.has_value(), "HasComponent<FuzzPod> mismatch");
    const auto* podPtr = registry.TryGetComponentPtr<FuzzPod>(e);
    FuzzAssert((podPtr != nullptr) == m.pod.has_value(), "TryGetComponentPtr<FuzzPod> mismatch");
    if (m.pod.has_value()) {
      FuzzAssert(*podPtr == *m.pod && registry.GetComponent<FuzzPod>(e) == *m.pod, "FuzzPod payload mismatch");
    }

    // FuzzAligned64 (over-aligned 64-byte)
    FuzzAssert(registry.HasComponent<FuzzAligned64>(e) == m.aligned_seed.has_value(),
               "HasComponent<FuzzAligned64> mismatch");
    const auto* alPtr = registry.TryGetComponentPtr<FuzzAligned64>(e);
    FuzzAssert((alPtr != nullptr) == m.aligned_seed.has_value(), "TryGetComponentPtr<FuzzAligned64> mismatch");
    if (m.aligned_seed.has_value()) {
      FuzzAssert((reinterpret_cast<uintptr_t>(alPtr) % 64) == 0, "FuzzAligned64 pointer is not 64-byte aligned");
      FuzzAssert(*alPtr == FuzzAligned64::FromSeed(*m.aligned_seed), "FuzzAligned64 payload mismatch");
    }

    // FuzzMoveOnly
    FuzzAssert(registry.HasComponent<FuzzMoveOnly>(e) == m.move_only.has_value(),
               "HasComponent<FuzzMoveOnly> mismatch");
    const auto* moPtr = registry.TryGetComponentPtr<FuzzMoveOnly>(e);
    FuzzAssert((moPtr != nullptr) == m.move_only.has_value(), "TryGetComponentPtr<FuzzMoveOnly> mismatch");
    if (m.move_only.has_value()) {
      FuzzAssert(moPtr->Value() == m.move_only->val && moPtr->label == m.move_only->label,
                 "FuzzMoveOnly payload mismatch");
    }

    // FuzzTrackedStr
    FuzzAssert(registry.HasComponent<FuzzTrackedStr>(e) == m.tracked_str.has_value(),
               "HasComponent<FuzzTrackedStr> mismatch");
    const auto* tsPtr = registry.TryGetComponentPtr<FuzzTrackedStr>(e);
    FuzzAssert((tsPtr != nullptr) == m.tracked_str.has_value(), "TryGetComponentPtr<FuzzTrackedStr> mismatch");
    if (m.tracked_str.has_value()) {
      FuzzAssert(tsPtr->magic == FuzzTrackedStr::kLiveMagic && tsPtr->text == *m.tracked_str,
                 "FuzzTrackedStr payload mismatch");
    }

    // PositionComponent
    FuzzAssert(registry.HasComponent<PositionComponent>(e) == m.pos.has_value(),
               "HasComponent<PositionComponent> mismatch");
    if (m.pos.has_value()) {
      const auto& p = registry.GetComponent<PositionComponent>(e);
      FuzzAssert(std::memcmp(&p.value, &m.pos->value, sizeof(p.value)) == 0, "PositionComponent payload mismatch");
    }

    // NameComponent
    FuzzAssert(registry.HasComponent<NameComponent>(e) == m.name.has_value(), "HasComponent<NameComponent> mismatch");
    if (m.name.has_value()) {
      FuzzAssert(registry.GetComponent<NameComponent>(e).name == *m.name, "NameComponent payload mismatch");
    }

    // Tags
    FuzzAssert(registry.HasTag<FuzzTagA>(e) == m.tag_a, "HasTag<FuzzTagA> mismatch");
    FuzzAssert(registry.HasTag<FuzzTagB>(e) == m.tag_b, "HasTag<FuzzTagB> mismatch");
    FuzzAssert(registry.HasTag<PoolableTag>(e) == m.tag_poolable, "HasTag<PoolableTag> mismatch");
    FuzzAssert(registry.HasTag(e, "stag_0") == m.stag_0, "HasTag(stag_0) mismatch");
    FuzzAssert(registry.HasTag(e, "stag_1") == m.stag_1, "HasTag(stag_1) mismatch");

    // Hierarchy: parent + children exact order + ForEachChild
    const auto regParent = registry.GetParent(e);
    FuzzAssert(regParent.has_value() == m.parent.has_value(), "GetParent presence mismatch");
    if (m.parent.has_value()) {
      FuzzAssert(regParent->id == *m.parent, "GetParent value mismatch");
    }
    const auto regChildren = registry.GetChildren(e);
    FuzzAssert(regChildren.size() == m.children.size(), "GetChildren size mismatch");
    for (size_t i = 0; i < m.children.size(); ++i) {
      FuzzAssert(regChildren[i].id == m.children[i], "GetChildren order/element mismatch");
    }
    size_t childVisitIdx = 0;
    registry.ForEachChild(e, [&](const Entity c) {
      FuzzAssert(childVisitIdx < m.children.size() && c.id == m.children[childVisitIdx], "ForEachChild mismatch");
      ++childVisitIdx;
    });
    FuzzAssert(childVisitIdx == m.children.size(), "ForEachChild count mismatch");

    // Pairs
    for (const auto& [relId, tgtId] : m.pairs) {
      FuzzAssert(registry.HasPair(e, Entity(relId), Entity(tgtId)), "Expected pair missing in Registry");
    }
  }

  // 4. Stale / destroyed entity rejection.
  for (const Entity dead : oracle.dead_list) {
    FuzzAssert(!registry.IsAlive(dead), "Stale dead handle reported alive");
    FuzzAssert(!registry.IsActive(dead), "Stale dead handle reported active");
    FuzzAssert(!registry.HasComponent<FuzzPod>(dead), "Stale dead handle HasComponent<FuzzPod>");
    FuzzAssert(registry.TryGetComponentPtr<FuzzPod>(dead) == nullptr, "Stale dead handle TryGetComponentPtr non-null");
    FuzzAssert(!registry.HasTag<FuzzTagA>(dead), "Stale dead handle HasTag<FuzzTagA>");
    FuzzAssert(!registry.HasTag(dead, "stag_0"), "Stale dead handle HasTag(stag_0)");
    FuzzAssert(!registry.GetParent(dead).has_value(), "Stale dead handle still has parent");
    FuzzAssert(registry.GetChildren(dead).empty(), "Stale dead handle still has children");
    FuzzAssert(registry.GetEntityLocation(dead).archetype == nullptr,
               "GetEntityLocation returned live archetype for stale dead handle");
    if (!oracle.live_list.empty()) {
      const Entity sampleLive = oracle.live_list.front();
      FuzzAssert(!registry.HasPair(sampleLive, oracle.rel_tag_0, dead), "HasPair returned true for stale dead target");
      FuzzAssert(!registry.HasPair(sampleLive, dead, sampleLive), "HasPair returned true for stale dead relationship");
      FuzzAssert(!registry.HasPair(dead, oracle.rel_tag_0, sampleLive), "HasPair returned true for stale dead author");
    }
  }

  // 5. Non-trivial live instance counters match oracle exactly.
  FuzzAssert(FuzzMoveOnly::live_count == static_cast<int64_t>(oracle.CountMoveOnly()),
             "FuzzMoveOnly live instance count mismatch (leak or double-destroy)");
  FuzzAssert(FuzzTrackedStr::live_count == static_cast<int64_t>(oracle.CountTrackedStr()),
             "FuzzTrackedStr live instance count mismatch (leak or double-destroy)");

  // 6. Hierarchy roots check.
  std::unordered_set<EntityID> expectedRoots;
  for (const Entity e : oracle.live_list) {
    const auto& m = oracle.entities.at(e.id);
    if (!m.children.empty() && !m.parent.has_value()) {
      expectedRoots.insert(e.id);
    }
  }
  std::unordered_set<EntityID> actualRoots;
  registry.ForEachHierarchyRoot([&](const Entity root) {
    FuzzAssert(actualRoots.insert(root.id).second, "Duplicate root in ForEachHierarchyRoot");
  });
  FuzzAssert(actualRoots == expectedRoots, "ForEachHierarchyRoot set disagrees with oracle");

  // 7. ComputeMemoryStats check.
  const auto mem = registry.ComputeMemoryStats();
  FuzzAssert(mem.occupiedSlots == oracle.live_list.size(), "ComputeMemoryStats occupiedSlots mismatch");
  FuzzAssert(mem.activeSlots == oracle.CountActive(), "ComputeMemoryStats activeSlots mismatch");

  // 8. Persistent incremental queries check (ForEach + ForEachChunk + GetCount).
  {
    qPod.Update();
    std::unordered_set<EntityID> expected;
    for (const Entity e : oracle.live_list) {
      const auto& m = oracle.entities.at(e.id);
      if (m.active && m.pod.has_value()) expected.insert(e.id);
    }
    FuzzAssert(qPod.GetCount() == expected.size(), "qPod GetCount mismatch");
    std::unordered_set<EntityID> seen;
    qPod.ForEach([&](const Entity e, const FuzzPod& p) {
      FuzzAssert(seen.insert(e.id).second, "qPod ForEach duplicate entity");
      FuzzAssert(expected.contains(e.id), "qPod ForEach unexpected entity");
      FuzzAssert(p == *oracle.entities.at(e.id).pod, "qPod ForEach payload mismatch");
    });
    FuzzAssert(seen == expected, "qPod ForEach missed entities");

    std::unordered_set<EntityID> chunkSeen;
    qPod.ForEachChunk([&](const size_t count, const Entity* ents, const FuzzPod* pods) {
      for (size_t i = 0; i < count; ++i) {
        FuzzAssert(chunkSeen.insert(ents[i].id).second, "qPod ForEachChunk duplicate entity");
        FuzzAssert(pods[i] == *oracle.entities.at(ents[i].id).pod, "qPod ForEachChunk payload mismatch");
      }
    });
    FuzzAssert(chunkSeen == expected, "qPod ForEachChunk set mismatch");
  }

  {
    qPodOptAlignedNoB.Update();
    std::unordered_set<EntityID> expected;
    for (const Entity e : oracle.live_list) {
      const auto& m = oracle.entities.at(e.id);
      if (m.active && m.pod.has_value() && !m.tag_b) expected.insert(e.id);
    }
    FuzzAssert(qPodOptAlignedNoB.GetCount() == expected.size(), "qPodOptAlignedNoB GetCount mismatch");
    std::unordered_set<EntityID> seen;
    qPodOptAlignedNoB.ForEach([&](const Entity e, const FuzzPod& p, const FuzzAligned64* al) {
      FuzzAssert(seen.insert(e.id).second, "qPodOptAlignedNoB duplicate entity");
      FuzzAssert(expected.contains(e.id), "qPodOptAlignedNoB unexpected entity");
      const auto& m = oracle.entities.at(e.id);
      FuzzAssert(p == *m.pod, "qPodOptAlignedNoB pod mismatch");
      FuzzAssert((al != nullptr) == m.aligned_seed.has_value(), "qPodOptAlignedNoB Opt<FuzzAligned64> nullability");
      if (al != nullptr) {
        FuzzAssert((reinterpret_cast<uintptr_t>(al) % 64) == 0, "qPodOptAlignedNoB unaligned pointer");
        FuzzAssert(*al == FuzzAligned64::FromSeed(*m.aligned_seed), "qPodOptAlignedNoB aligned payload mismatch");
      }
    });
    FuzzAssert(seen == expected, "qPodOptAlignedNoB set mismatch");
  }

  {
    qMoveInactiveWithA.Update();
    std::unordered_set<EntityID> expected;
    for (const Entity e : oracle.live_list) {
      const auto& m = oracle.entities.at(e.id);
      if (m.move_only.has_value() && m.tag_a) expected.insert(e.id);
    }
    FuzzAssert(qMoveInactiveWithA.GetCount() == expected.size(), "qMoveInactiveWithA GetCount mismatch");
    std::unordered_set<EntityID> seen;
    qMoveInactiveWithA.ForEach([&](const Entity e, const FuzzMoveOnly& mo) {
      FuzzAssert(seen.insert(e.id).second, "qMoveInactiveWithA duplicate entity");
      FuzzAssert(expected.contains(e.id), "qMoveInactiveWithA unexpected entity");
      const auto& m = oracle.entities.at(e.id);
      FuzzAssert(mo.Value() == m.move_only->val && mo.label == m.move_only->label,
                 "qMoveInactiveWithA payload mismatch");
    });
    FuzzAssert(seen == expected, "qMoveInactiveWithA set mismatch");
  }
}

Entity PickLiveOrStale(FuzzedDataProvider& fdp, const Oracle& oracle, const bool allowStale) {
  if (allowStale && !oracle.dead_list.empty() && fdp.ConsumeIntegralInRange<uint8_t>(0, 7) == 0) {
    return oracle.dead_list[fdp.ConsumeIntegralInRange<size_t>(0, oracle.dead_list.size() - 1)];
  }
  if (!oracle.live_list.empty()) {
    return oracle.live_list[fdp.ConsumeIntegralInRange<size_t>(0, oracle.live_list.size() - 1)];
  }
  return Entity(fdp.ConsumeIntegral<EntityID>());
}

std::string ConsumeShortString(FuzzedDataProvider& fdp) { return fdp.ConsumeRandomLengthString(16); }

enum class Op : uint8_t {
  CreateEntity = 0,
  CreateEntityWithBundle,
  BlamEntity,
  BlamStaleOrBogus,
  AddComponent,
  RemoveComponent,
  AddTag,
  RemoveTag,
  Activate,
  Deactivate,
  SetParent,
  ReorderChildren,
  AddPair,
  RemovePair,
  QueueBlam,
  QueueDespawn,
  RegistryUpdate,
  CommandBufferDuringQuery,
  PoolSpawn,
  BulkSpawnAndPrune,
  ClearUserEntities,
  QueryVerifyFresh,
  StateInspectorCheck,
  SystemDagAndTimingCheck,
  GrowEntityPoolBeyond1000,
  OversizedArchetypeCheck,
  CheckInvariantsNow,
  kMaxValue = CheckInvariantsNow
};

}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
  Logger::Init();
  Logger::SetLevel("off");
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, const size_t size) {
  if (size == 0 || size > 65536) {
    return 0;
  }

  FuzzedDataProvider fdp(data, size);
  FuzzMoveOnly::live_count = 0;
  FuzzTrackedStr::live_count = 0;

  {
    Registry registry;
    Oracle oracle;

    oracle.rel_tag_0 = registry.TagId("rel_0");
    oracle.rel_tag_1 = registry.TagId("rel_1");
    oracle.child_of_rel = registry.ChildOfEntity();

    // Optionally install EntityPoolManager singleton so pooled despawns and spawns are tested.
    if (fdp.ConsumeBool()) {
      auto& pool = registry.Set<EntityPoolManager>(EntityPoolManager{});
      oracle.pool_id = pool.RegisterPool<FuzzPod>(registry, [&oracle](Registry& reg) {
        const Entity e = reg.CreateEntityWithBundle(FuzzPod{1, 2, 3});
        reg.AddTag<PoolableTag>(e);
        ModelEntity m;
        m.pod = FuzzPod{1, 2, 3};
        m.tag_poolable = true;
        oracle.AddLive(e, std::move(m));
        return e;
      });
      oracle.pool_registered = true;
      // RegisterPool immediately deactivates and parks the sample entity.
      const Entity sampleEntity = oracle.live_list.back();
      oracle.entities[sampleEntity.id].active = false;
      oracle.pool_free_list.push_back(sampleEntity);
    }

    auto qPod = registry.CreateQuery<FuzzPod>();
    auto qPodOptAlignedNoB = registry.CreateQuery<FuzzPod, Opt<FuzzAligned64>>();
    qPodOptAlignedNoB->Without<FuzzTagB>();
    qPodOptAlignedNoB->Update();
    auto qMoveInactiveWithA = registry.CreateQuery<FuzzMoveOnly>();
    qMoveInactiveWithA->With<FuzzTagA>().IncludeInactive();
    qMoveInactiveWithA->Update();

    CommandBuffer cmdBuf(8);  // Small buffer to exercise overflow_buffer frequently.
    bool didGrowBeyond1000 = false;
    bool didSystemDagCheck = false;
    bool didOversizedCheck = false;

    constexpr size_t kMaxEntities = 300;
    constexpr size_t kMaxOps = 256;

    for (size_t step = 0; step < kMaxOps && fdp.remaining_bytes() > 0; ++step) {
      const Op op = fdp.ConsumeEnum<Op>();

      switch (op) {
        case Op::CreateEntity: {
          if (oracle.live_list.size() >= kMaxEntities) break;
          const Entity e = registry.CreateEntity();
          oracle.AddLive(e);
          break;
        }

        case Op::CreateEntityWithBundle: {
          if (oracle.live_list.size() >= kMaxEntities) break;
          const uint8_t shape = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
          const FuzzPod pod{fdp.ConsumeIntegral<int32_t>(), fdp.ConsumeIntegral<int32_t>(),
                            fdp.ConsumeIntegral<uint32_t>()};
          if (shape == 0) {
            const uint64_t seed = fdp.ConsumeIntegral<uint64_t>();
            const Entity e = registry.CreateEntityWithBundle(pod, FuzzAligned64::FromSeed(seed));
            ModelEntity m;
            m.pod = pod;
            m.aligned_seed = seed;
            oracle.AddLive(e, std::move(m));
          } else if (shape == 1) {
            const int64_t v = fdp.ConsumeIntegral<int64_t>();
            std::string lbl = ConsumeShortString(fdp);
            const Entity e = registry.CreateEntityWithBundle(pod, FuzzMoveOnly(v, lbl));
            ModelEntity m;
            m.pod = pod;
            m.move_only = ModelMoveOnly{v, std::move(lbl)};
            oracle.AddLive(e, std::move(m));
          } else if (shape == 2) {
            std::string txt = ConsumeShortString(fdp);
            const float px = fdp.ConsumeFloatingPoint<float>();
            const float py = fdp.ConsumeFloatingPoint<float>();
            const Entity e =
                registry.CreateEntityWithBundle(FuzzTrackedStr(txt), PositionComponent{{px, py}}, NameComponent{txt});
            ModelEntity m;
            m.tracked_str = txt;
            m.pos = PositionComponent{{px, py}};
            m.name = std::move(txt);
            oracle.AddLive(e, std::move(m));
          } else {
            const int64_t v = fdp.ConsumeIntegral<int64_t>();
            std::string lbl = ConsumeShortString(fdp);
            const uint64_t seed = fdp.ConsumeIntegral<uint64_t>();
            const Entity e = registry.CreateEntityWithBundle(pod, FuzzAligned64::FromSeed(seed), FuzzMoveOnly(v, lbl));
            ModelEntity m;
            m.pod = pod;
            m.aligned_seed = seed;
            m.move_only = ModelMoveOnly{v, std::move(lbl)};
            oracle.AddLive(e, std::move(m));
          }
          break;
        }

        case Op::BlamEntity: {
          if (oracle.live_list.empty()) break;
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/false);
          registry.BlamEntity(e);
          oracle.BlamEntity(e);
          break;
        }

        case Op::BlamStaleOrBogus: {
          Entity target{kInvalidEntityID};
          if (!oracle.dead_list.empty() && fdp.ConsumeBool()) {
            target = oracle.dead_list[fdp.ConsumeIntegralInRange<size_t>(0, oracle.dead_list.size() - 1)];
          } else {
            target = Entity(fdp.ConsumeIntegral<EntityID>());
            if (oracle.IsAlive(target)) break;  // Only test non-live targets here.
          }
          registry.BlamEntity(target);
          break;
        }

        case Op::AddComponent: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 5);
          const bool alive = oracle.IsAlive(e);
          if (which == 0) {
            const FuzzPod pod{fdp.ConsumeIntegral<int32_t>(), fdp.ConsumeIntegral<int32_t>(),
                              fdp.ConsumeIntegral<uint32_t>()};
            registry.AddComponent(e, pod);
            if (alive) oracle.entities[e.id].pod = pod;
          } else if (which == 1) {
            const uint64_t seed = fdp.ConsumeIntegral<uint64_t>();
            registry.AddComponent(e, FuzzAligned64::FromSeed(seed));
            if (alive) oracle.entities[e.id].aligned_seed = seed;
          } else if (which == 2) {
            const int64_t v = fdp.ConsumeIntegral<int64_t>();
            std::string lbl = ConsumeShortString(fdp);
            registry.AddComponent(e, FuzzMoveOnly(v, lbl));
            if (alive) oracle.entities[e.id].move_only = ModelMoveOnly{v, std::move(lbl)};
          } else if (which == 3) {
            std::string txt = ConsumeShortString(fdp);
            registry.AddComponent(e, FuzzTrackedStr(txt));
            if (alive) oracle.entities[e.id].tracked_str = std::move(txt);
          } else if (which == 4) {
            const float px = fdp.ConsumeFloatingPoint<float>();
            const float py = fdp.ConsumeFloatingPoint<float>();
            registry.AddComponent(e, PositionComponent{{px, py}});
            if (alive) oracle.entities[e.id].pos = PositionComponent{{px, py}};
          } else {
            std::string nm = ConsumeShortString(fdp);
            registry.AddComponent(e, NameComponent{nm});
            if (alive) oracle.entities[e.id].name = std::move(nm);
          }
          break;
        }

        case Op::RemoveComponent: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 5);
          const bool alive = oracle.IsAlive(e);
          if (which == 0) {
            registry.RemoveComponent<FuzzPod>(e);
            if (alive) oracle.entities[e.id].pod.reset();
          } else if (which == 1) {
            registry.RemoveComponent<FuzzAligned64>(e);
            if (alive) oracle.entities[e.id].aligned_seed.reset();
          } else if (which == 2) {
            registry.RemoveComponent<FuzzMoveOnly>(e);
            if (alive) oracle.entities[e.id].move_only.reset();
          } else if (which == 3) {
            registry.RemoveComponent<FuzzTrackedStr>(e);
            if (alive) oracle.entities[e.id].tracked_str.reset();
          } else if (which == 4) {
            registry.RemoveComponent<PositionComponent>(e);
            if (alive) oracle.entities[e.id].pos.reset();
          } else {
            registry.RemoveComponent<NameComponent>(e);
            if (alive) oracle.entities[e.id].name.reset();
          }
          break;
        }

        case Op::AddTag: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 4);
          const bool alive = oracle.IsAlive(e);
          if (which == 0) {
            registry.AddTag<FuzzTagA>(e);
            if (alive) oracle.entities[e.id].tag_a = true;
          } else if (which == 1) {
            registry.AddTag<FuzzTagB>(e);
            if (alive) oracle.entities[e.id].tag_b = true;
          } else if (which == 2) {
            registry.AddTag<PoolableTag>(e);
            if (alive) oracle.entities[e.id].tag_poolable = true;
          } else if (which == 3) {
            registry.AddTag(e, "stag_0");
            if (alive) oracle.entities[e.id].stag_0 = true;
          } else {
            registry.AddTag(e, "stag_1");
            if (alive) oracle.entities[e.id].stag_1 = true;
          }
          break;
        }

        case Op::RemoveTag: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 4);
          const bool alive = oracle.IsAlive(e);
          if (which == 0) {
            registry.RemoveTag<FuzzTagA>(e);
            if (alive) oracle.entities[e.id].tag_a = false;
          } else if (which == 1) {
            registry.RemoveTag<FuzzTagB>(e);
            if (alive) oracle.entities[e.id].tag_b = false;
          } else if (which == 2) {
            registry.RemoveTag<PoolableTag>(e);
            if (alive) oracle.entities[e.id].tag_poolable = false;
          } else if (which == 3) {
            registry.RemoveTag(e, "stag_0");
            if (alive) oracle.entities[e.id].stag_0 = false;
          } else {
            registry.RemoveTag(e, "stag_1");
            if (alive) oracle.entities[e.id].stag_1 = false;
          }
          break;
        }

        case Op::Activate: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          registry.Activate(e);
          if (oracle.IsAlive(e)) oracle.entities[e.id].active = true;
          break;
        }

        case Op::Deactivate: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          registry.Deactivate(e);
          if (oracle.IsAlive(e)) oracle.entities[e.id].active = false;
          break;
        }

        case Op::SetParent: {
          const Entity child = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const Entity parent = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          registry.SetParent(child, parent);
          oracle.SetParent(child, parent);
          break;
        }

        case Op::ReorderChildren: {
          if (oracle.live_list.empty()) break;
          const Entity parent = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const size_t n = fdp.ConsumeIntegralInRange<size_t>(0, 6);
          std::vector<Entity> order;
          order.reserve(n);
          for (size_t i = 0; i < n; ++i) {
            order.push_back(PickLiveOrStale(fdp, oracle, /*allowStale=*/true));
          }
          registry.ReorderChildren(parent, order);
          oracle.ReorderChildren(parent, order);
          break;
        }

        case Op::AddPair: {
          const Entity author = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const Entity target = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t relMode = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
          Entity rel = oracle.rel_tag_0;
          bool relValid = true;
          if (relMode == 1) {
            rel = oracle.rel_tag_1;
          } else if (relMode == 2) {
            rel = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
            relValid = oracle.IsAlive(rel);
          }
          registry.AddPair(author, rel, target);
          if (oracle.IsAlive(author) && oracle.IsAlive(target) && relValid) {
            oracle.entities[author.id].pairs.insert({rel.id, target.id});
          }
          break;
        }

        case Op::RemovePair: {
          const Entity author = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const Entity target = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          const uint8_t relMode = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
          Entity rel = oracle.rel_tag_0;
          bool relValid = true;
          if (relMode == 1) {
            rel = oracle.rel_tag_1;
          } else if (relMode == 2) {
            rel = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
            relValid = oracle.IsAlive(rel);
          }
          registry.RemovePair(author, rel, target);
          if (oracle.IsAlive(author) && oracle.IsAlive(target) && relValid) {
            oracle.entities[author.id].pairs.erase({rel.id, target.id});
          }
          break;
        }

        case Op::QueueBlam: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          registry.QueueBlamEntity(e);
          oracle.QueueBlam(e);
          break;
        }

        case Op::QueueDespawn: {
          const Entity e = PickLiveOrStale(fdp, oracle, /*allowStale=*/true);
          registry.QueueDespawnEntity(e);
          oracle.QueueDespawn(e);
          break;
        }

        case Op::RegistryUpdate: {
          const uint8_t mode = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
          if (mode == 0) {
            registry.Update(1.0f / 60.0f);
          } else if (mode == 1) {
            registry.UpdateSimulation(1.0f / 60.0f);
          } else {
            registry.UpdatePresentation(1.0f / 60.0f);
          }
          oracle.FlushPending();
          break;
        }

        case Op::CommandBufferDuringQuery: {
          struct RecordedEntityCmd {
            bool is_blam = false;
            Entity entity{};
            uint64_t seq = 0;
          };
          struct RecordedDeferred {
            enum class Kind : uint8_t { AddStr, RemStr, AddTagA, RemTagA } kind{};
            Entity entity{};
            uint64_t seq = 0;
            std::string payload;
          };
          std::vector<RecordedEntityCmd> recEnt;
          std::vector<RecordedDeferred> recDef;
          uint64_t seq = 0;

          qPod->Update();
          const uint8_t mask = fdp.ConsumeIntegral<uint8_t>();
          const bool doClearInstead = fdp.ConsumeIntegralInRange<uint8_t>(0, 7) == 0;

          qPod->ForEach([&](const Entity e, const FuzzPod&) {
            const uint8_t act = static_cast<uint8_t>((e.GetId() + mask) % 6);
            if (act == 0) {
              std::string s1 = "cb1_" + std::to_string(e.GetId());
              std::string s2 = "cb2_" + std::to_string(e.GetId());
              cmdBuf.AddComponent(e, FuzzTrackedStr(s1));
              recDef.push_back({RecordedDeferred::Kind::AddStr, e, seq++, std::move(s1)});
              // Second command on the same entity exercises same-entity sequence tie-break in Playback.
              cmdBuf.AddComponent(e, FuzzTrackedStr(s2));
              recDef.push_back({RecordedDeferred::Kind::AddStr, e, seq++, std::move(s2)});
            } else if (act == 1) {
              cmdBuf.RemoveComponent<FuzzTrackedStr>(e);
              recDef.push_back({RecordedDeferred::Kind::RemStr, e, seq++, {}});
            } else if (act == 2) {
              cmdBuf.AddTag<FuzzTagA>(e);
              recDef.push_back({RecordedDeferred::Kind::AddTagA, e, seq++, {}});
            } else if (act == 3) {
              cmdBuf.RemoveTag<FuzzTagA>(e);
              recDef.push_back({RecordedDeferred::Kind::RemTagA, e, seq++, {}});
            } else if (act == 4) {
              cmdBuf.EmplaceBlam(e);
              recEnt.push_back({true, e, seq++});
              // Second entity command on same entity exercises EntityCommand sequence tie-break.
              cmdBuf.EmplaceDespawn(e);
              recEnt.push_back({false, e, seq++});
            } else {
              cmdBuf.EmplaceDespawn(e);
              recEnt.push_back({false, e, seq++});
            }
          });

          // Also queue a couple of stale handles into the CommandBuffer.
          if (!oracle.dead_list.empty()) {
            const Entity stale = oracle.dead_list.back();
            cmdBuf.AddComponent(stale, FuzzTrackedStr("stale"));
            recDef.push_back({RecordedDeferred::Kind::AddStr, stale, seq++, "stale"});
            cmdBuf.EmplaceBlam(stale);
            recEnt.push_back({true, stale, seq++});
          }

          if (doClearInstead) {
            cmdBuf.Clear();
          } else {
            cmdBuf.Playback(&registry);
            std::sort(recEnt.begin(), recEnt.end(), [](const auto& a, const auto& b) {
              if (a.entity.id != b.entity.id) return a.entity.id < b.entity.id;
              return a.seq < b.seq;
            });
            for (const auto& c : recEnt) {
              if (c.is_blam) {
                oracle.QueueBlam(c.entity);
              } else {
                oracle.QueueDespawn(c.entity);
              }
            }
            std::sort(recDef.begin(), recDef.end(), [](const auto& a, const auto& b) {
              if (a.entity.id != b.entity.id) return a.entity.id < b.entity.id;
              return a.seq < b.seq;
            });
            for (const auto& d : recDef) {
              if (!oracle.IsAlive(d.entity)) continue;
              auto& m = oracle.entities[d.entity.id];
              switch (d.kind) {
                case RecordedDeferred::Kind::AddStr:
                  m.tracked_str = d.payload;
                  break;
                case RecordedDeferred::Kind::RemStr:
                  m.tracked_str.reset();
                  break;
                case RecordedDeferred::Kind::AddTagA:
                  m.tag_a = true;
                  break;
                case RecordedDeferred::Kind::RemTagA:
                  m.tag_a = false;
                  break;
              }
            }
          }
          break;
        }

        case Op::PoolSpawn: {
          if (!oracle.pool_registered || oracle.live_list.size() >= kMaxEntities) break;
          auto& pool = registry.Get<EntityPoolManager>();
          const size_t beforeLive = oracle.live_list.size();
          const Entity spawned = pool.Spawn(registry, oracle.pool_id);
          // Mirror pool reuse vs factory creation in oracle.
          bool reused = false;
          while (!oracle.pool_free_list.empty()) {
            const Entity cand = oracle.pool_free_list.back();
            oracle.pool_free_list.pop_back();
            if (!oracle.IsAlive(cand) || oracle.entities[cand.id].active ||
                !Oracle::IsPoolShape(oracle.entities[cand.id])) {
              continue;
            }
            // Must match spawned entity if pool reused it.
            FuzzAssert(cand == spawned, "EntityPoolManager::Spawn returned unexpected entity");
            oracle.entities[cand.id].active = true;
            oracle.entities[cand.id].pod = FuzzPod{};
            reused = true;
            break;
          }
          if (!reused) {
            // Factory ran and already added spawned to oracle.
            FuzzAssert(oracle.live_list.size() == beforeLive + 1 && oracle.IsAlive(spawned),
                       "EntityPoolManager::Spawn factory did not register live entity");
          }
          if (fdp.ConsumeIntegralInRange<uint8_t>(0, 7) == 0) {
            // Exercise direct Park() and invalid pool_id error handling.
            pool.Park(registry, spawned);
            oracle.DetachForPool(spawned);
            oracle.entities[spawned.id].active = false;
            oracle.pool_free_list.push_back(spawned);

            bool threwInvalidPool = false;
            try {
              (void)pool.Spawn(registry, 999999999ULL);
            } catch (const std::runtime_error&) {
              threwInvalidPool = true;
            }
            FuzzAssert(threwInvalidPool, "EntityPoolManager::Spawn must throw on unregistered pool_id");
          }
          break;
        }

        case Op::BulkSpawnAndPrune: {
          if (oracle.live_list.size() + 40 > kMaxEntities) break;
          // 40 entities of 512-byte FuzzAligned64 guaranteed to span >= 2 chunks (~31/chunk).
          std::vector<Entity> batch;
          batch.reserve(40);
          const uint64_t baseSeed = fdp.ConsumeIntegral<uint64_t>();
          for (size_t i = 0; i < 40; ++i) {
            const uint64_t seed = baseSeed + i;
            const Entity e = registry.CreateEntityWithBundle(FuzzAligned64::FromSeed(seed));
            ModelEntity m;
            m.aligned_seed = seed;
            oracle.AddLive(e, std::move(m));
            batch.push_back(e);
          }
          // Prune chunk 0 (first 33 entities) to force interior chunk move & relocation.
          const size_t killCount = fdp.ConsumeIntegralInRange<size_t>(1, 35);
          for (size_t i = 0; i < killCount; ++i) {
            registry.BlamEntity(batch[i]);
            oracle.BlamEntity(batch[i]);
          }
          break;
        }

        case Op::ClearUserEntities: {
          registry.ClearUserEntities();
          oracle.ClearAll();
          break;
        }

        case Op::QueryVerifyFresh: {
          // Fresh ContextFacade query on <FuzzPod, FuzzTrackedStr>
          auto qFacade = registry.CreateQuery<FuzzPod, FuzzTrackedStr>();
          qFacade->WithTag("stag_0");
          qFacade->Update();
          std::unordered_set<EntityID> expected;
          for (const Entity e : oracle.live_list) {
            const auto& m = oracle.entities.at(e.id);
            if (m.active && m.pod.has_value() && m.tracked_str.has_value() && m.stag_0) {
              expected.insert(e.id);
            }
          }
          std::unordered_set<EntityID> seen;
          qFacade->ForEach([&](ContextFacade& ctx, const Entity e, const FuzzPod& p, const FuzzTrackedStr& s) {
            FuzzAssert(ctx.GetEntity() == e, "ContextFacade::GetEntity mismatch");
            FuzzAssert(&ctx.Component<FuzzPod>() == &p, "ContextFacade::Component<FuzzPod> pointer mismatch");
            FuzzAssert(seen.insert(e.id).second, "qFacade duplicate entity");
            FuzzAssert(s.text == *oracle.entities.at(e.id).tracked_str, "qFacade tracked_str mismatch");
          });
          FuzzAssert(seen == expected, "qFacade set mismatch");

          // Fresh ParallelForEach on FuzzAligned64 (alternating serial-gated and parallel thresholds)
          auto qAlign = registry.CreateQuery<FuzzAligned64>();
          qAlign->Update();
          std::atomic<size_t> parallelCount{0};
          const size_t threshold = fdp.ConsumeBool() ? 1 : 10000;
          qAlign->ParallelForEach(
              [&](const Entity e, const FuzzAligned64& al) {
                FuzzAssert((reinterpret_cast<uintptr_t>(&al) % 64) == 0, "ParallelForEach unaligned FuzzAligned64");
                const auto it = oracle.entities.find(e.id);
                FuzzAssert(it != oracle.entities.end() && it->second.alive && it->second.active &&
                               it->second.aligned_seed.has_value(),
                           "ParallelForEach visited unexpected entity");
                FuzzAssert(al == FuzzAligned64::FromSeed(*it->second.aligned_seed), "ParallelForEach payload mismatch");
                parallelCount.fetch_add(1, std::memory_order_relaxed);
              },
              /*serialBelowEntities=*/threshold);
          size_t expectedAlign = 0;
          for (const Entity e : oracle.live_list) {
            const auto& m = oracle.entities.at(e.id);
            if (m.active && m.aligned_seed.has_value()) ++expectedAlign;
          }
          FuzzAssert(parallelCount.load() == expectedAlign, "ParallelForEach count mismatch");
          break;
        }

        case Op::StateInspectorCheck: {
          using octarine::inspect::StateInspector;
          const std::string summary = StateInspector::DumpSummary(registry, step);
          FuzzAssert(
              summary.find("\"user_entity_count\": " + std::to_string(oracle.live_list.size())) != std::string::npos,
              "StateInspector::DumpSummary user_entity_count mismatch");
          const std::string entitiesJson = StateInspector::DumpEntities(registry);
          FuzzAssert(entitiesJson.find("\"count\": " + std::to_string(oracle.live_list.size())) != std::string::npos,
                     "StateInspector::DumpEntities count mismatch");

          if (!oracle.live_list.empty()) {
            const Entity e = oracle.live_list.front();
            const std::string ej = StateInspector::DumpEntity(registry, e);
            FuzzAssert(ej.find("\"id\": " + std::to_string(e.GetId())) != std::string::npos &&
                           ej != R"({"error": "Entity is not alive"})",
                       "DumpEntity returned error for live entity");
          }
          if (!oracle.dead_list.empty()) {
            const Entity dead = oracle.dead_list.back();
            const std::string dj = StateInspector::DumpEntity(registry, dead);
            FuzzAssert(dj == R"({"error": "Entity is not alive"})", "DumpEntity did not return error for dead entity");
          }
          (void)StateInspector::QueryComponents(registry, {"PositionComponent"});
          const uint64_t h1 = StateInspector::ComputeStateHash(registry);
          const uint64_t h2 = StateInspector::ComputeStateHash(registry);
          FuzzAssert(h1 == h2, "StateInspector::ComputeStateHash not deterministic");
          const std::string c1 = StateInspector::DumpCanonicalState(registry);
          const std::string c2 = StateInspector::DumpCanonicalState(registry);
          FuzzAssert(StateInspector::DiffSnapshots(c1, c2).empty(), "DiffSnapshots of identical states non-empty");

          // Exercise full StateInspector component serialization, unquantized floats, and snapshot diffing.
          if (fdp.ConsumeIntegralInRange<uint8_t>(0, 3) == 0) {
            Registry inspectReg;
            const float f1 = fdp.ConsumeFloatingPoint<float>();
            const float f2 = fdp.ConsumeFloatingPoint<float>();
            const Entity ie = inspectReg.CreateEntityWithBundle(
                PositionComponent{{f1, f2}}, RigidBodyComponent{{f2, f1}},
                GlobalTransformComponent{{f1, f2}, {1.0f, 1.0f}, f1, {0.0f, 0.0f}},
                BoxColliderComponent{10, 20, {f1, f2}, true}, CircleColliderComponent{5.0f, {f1, f2}, false},
                CapsuleColliderComponent{{0.0f, 0.0f}, {f1, f2}, 2.0f, true},
                TriangleColliderComponent{{0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, false},
                LineColliderComponent{{0.0f, 0.0f}, {f1, f2}, true}, NameComponent{ConsumeShortString(fdp)},
                LifetimeComponent{2.0f}, UIRectComponent{0.0f, 0.0f, 10.0f, 10.0f, 1},
                UILayoutBoxComponent{10.0f, 20.0f, true}, UIScrollComponent{0.0f, f1, 100.0f}, UIFocusComponent{});
            octarine::inspect::InspectOptions rawOpts;
            rawOpts.quantizeFloats = false;
            const std::string qDump = StateInspector::DumpEntity(inspectReg, ie);
            const std::string rDump = StateInspector::DumpEntity(inspectReg, ie, rawOpts);
            FuzzAssert(!qDump.empty() && !rDump.empty(), "StateInspector full component DumpEntity non-empty");
            const std::string diff = StateInspector::DiffSnapshots(qDump, qDump + "\nextra_line");
            FuzzAssert(!diff.empty(), "DiffSnapshots detects divergence");
            (void)StateInspector::ComputeStateHash(inspectReg);
            (void)StateInspector::DumpCanonicalState(inspectReg);
          }
          break;
        }

        case Op::SystemDagAndTimingCheck: {
          if (didSystemDagCheck) break;
          didSystemDagCheck = true;

          Registry sysReg;
          const Entity se = sysReg.CreateEntityWithBundle(FuzzPod{1, 2, 3});
          (void)se;
          sysReg.SetPaused(fdp.ConsumeBool());
          sysReg.SetSystemTimingEnabled(fdp.ConsumeBool());

          std::vector<int> trace;
          struct CmdSys {
            std::vector<int>* tracePtr;
            bool allowRun;
            CommandBuffer cb{4};
            bool Prepare(Registry*) const { return allowRun; }
            void operator()(const Entity e, FuzzPod& p) {
              tracePtr->push_back(0);
              ++p.seq;
              cb.AddTag<FuzzTagA>(e);
            }
            const CommandBuffer& GetCommandBuffer() const { return cb; }
          };

          const bool allowSys0 = fdp.ConsumeBool();
          auto s0 = sysReg.RegisterSystem<FuzzPod>(CmdSys{&trace, allowSys0});
          auto s1 = sysReg.RegisterBulkSystem<FuzzPod>([&](ContextFacade& ctx) {
            (void)ctx.IsPaused();
            trace.push_back(1);
          });
          auto s2 = sysReg.RegisterParallelSystem<FuzzPod>(
              [&](const Entity, const float dt, FuzzPod& p) {
                if (dt >= 0.0f) p.x += 1;
              },
              /*serialBelowEntities=*/1);

          sysReg.SetPhase(s1, fdp.ConsumeBool() ? SystemPhase::Presentation : SystemPhase::Simulation);
          sysReg.SetPhase(9999, SystemPhase::Presentation);  // invalid SystemId path
          (void)sysReg.GetPhase(s1.Id());
          (void)sysReg.GetPhase(9999);
          (void)sysReg.GetSystemName(s0.Id());

          // Add ordering edges (including invalid self-edge and optional cycle).
          sysReg.Order(s0).After(s0);  // invalid self-edge (ignored)
          const bool makeCycle = fdp.ConsumeBool();
          if (makeCycle) {
            sysReg.Order(s0).After(s2);
            sysReg.Order(s2).After(s0);
            bool caughtCycle = false;
            try {
              sysReg.Update(1.0f / 60.0f);
            } catch (const std::runtime_error&) {
              caughtCycle = true;
            }
            FuzzAssert(caughtCycle, "Registry::Update must throw on system ordering cycle");
          } else {
            sysReg.Order(s2).Before(s0);
            sysReg.Update(1.0f / 60.0f);
            if (sysReg.IsSystemTimingEnabled()) {
              FuzzAssert(sysReg.GetLastSystemTimingsNs().size() == sysReg.GetSystemCount(),
                         "System timings vector size mismatch");
            }
            sysReg.SetSystemTimingEnabled(false);
            FuzzAssert(sysReg.GetLastSystemTimingsNs().empty(), "Disabling timing clears timings");
          }
          break;
        }

        case Op::GrowEntityPoolBeyond1000: {
          if (didGrowBeyond1000) break;
          didGrowBeyond1000 = true;

          // Exercise EntityManager growth past kStartingEntityPoolSize (1000) and slot reuse.
          Registry bigReg;
          std::vector<Entity> created;
          created.reserve(1010);
          for (size_t i = 0; i < 1010; ++i) {
            created.push_back(bigReg.CreateEntity());
          }
          FuzzAssert(bigReg.GetUserEntityCount() == 1010, "bigReg entity count == 1010");
          bigReg.QueueBlamEntity(created.back());  // resizes pending_blam_seen_ past 1000
          bigReg.Update(1.0f / 60.0f);
          FuzzAssert(!bigReg.IsAlive(created.back()), "entity past slot 1000 blammed via Update");
          bigReg.ValidateInvariants();
          break;
        }

        case Op::OversizedArchetypeCheck: {
          if (didOversizedCheck) break;
          didOversizedCheck = true;

          struct GiantA {
            std::array<char, 9000> buf{};
          };
          struct GiantB {
            std::array<char, 9000> buf{};
          };
          Registry giantReg;
          const Entity e = giantReg.CreateEntityWithBundle(GiantA{});
          bool caught = false;
          try {
            giantReg.AddComponent(e, GiantB{});
          } catch (const std::length_error&) {
            caught = true;
          }
          FuzzAssert(caught, "Oversized archetype (>16KB) must throw std::length_error");
          FuzzAssert(giantReg.IsAlive(e) && giantReg.HasComponent<GiantA>(e) && !giantReg.HasComponent<GiantB>(e),
                     "Entity remains intact after oversized archetype std::length_error");
          giantReg.ValidateInvariants();
          break;
        }

        case Op::CheckInvariantsNow: {
          VerifyAllInvariants(registry, oracle, *qPod, *qPodOptAlignedNoB, *qMoveInactiveWithA);
          break;
        }
      }

      if ((step + 1) % 16 == 0) {
        VerifyAllInvariants(registry, oracle, *qPod, *qPodOptAlignedNoB, *qMoveInactiveWithA);
      }
    }

    // Teardown verification before Registry destruction.
    VerifyAllInvariants(registry, oracle, *qPod, *qPodOptAlignedNoB, *qMoveInactiveWithA);
  }

  // Post-Registry-destruction leak check: EVERY non-trivial component must have been destroyed.
  FuzzAssert(FuzzMoveOnly::live_count == 0, "FuzzMoveOnly leaked after Registry destruction");
  FuzzAssert(FuzzTrackedStr::live_count == 0, "FuzzTrackedStr leaked after Registry destruction");

  return 0;
}
