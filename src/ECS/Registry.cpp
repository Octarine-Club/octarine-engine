#include "Registry.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <set>
#include <stdexcept>

#include "CommandBuffer.h"
#include "ECS/EntityPool.h"
#include "General/Logger.h"
#include "General/PerfUtils.h"
#include "Query.h"

namespace {
// Names of the systems still blocked (indegree > 0) when Kahn's algorithm stalls — i.e. the
// members of the constraint cycle, for the error message.
std::string CollectBlockedSystemNames(const std::vector<RegisteredSystem>& systems,
                                      const std::vector<size_t>& indegree) {
  std::string names;
  for (size_t i = 0; i < systems.size(); ++i) {
    if (indegree[i] > 0) {
      if (!names.empty()) names += ", ";
      names += systems[i].GetName();
    }
  }
  return names;
}
}  // namespace

void Registry::SetPhase(const SystemId id, const SystemPhase phase) {
  if (id >= systems_.size()) {
    Logger::Error("Registry::SetPhase: invalid system id (" + std::to_string(id) + ")");
    return;
  }
  if (systems_[id].phase != phase) {
    systems_[id].phase = phase;
    system_order_dirty_ = true;
  }
}

SystemPhase Registry::GetPhase(const SystemId id) const {
  if (id >= systems_.size()) {
    return SystemPhase::Simulation;
  }
  return systems_[id].phase;
}

void Registry::AddOrderEdge(const SystemId before, const SystemId after) {
  if (before >= systems_.size() || after >= systems_.size() || before == after) {
    Logger::Error("Registry::Order: invalid system ordering edge (" + std::to_string(before) + " -> " +
                  std::to_string(after) + ")");
    return;
  }
  system_order_edges_.emplace_back(before, after);
  system_order_dirty_ = true;
}

void Registry::RebuildExecutionOrder() {
  const size_t count = systems_.size();
  std::vector<std::vector<SystemId>> adjacency(count);
  std::vector<size_t> indegree(count, 0);
  for (const auto& [before, after] : system_order_edges_) {
    adjacency[before].push_back(after);
    ++indegree[after];
  }

  // Kahn's algorithm. The ready set is ordered ascending by SystemId, so the lowest-registered
  // ready system always runs next — unconstrained systems keep exact registration order.
  std::set<SystemId> ready;
  for (SystemId i = 0; i < count; ++i) {
    if (indegree[i] == 0) ready.insert(i);
  }

  system_execution_order_.clear();
  system_execution_order_.reserve(count);
  while (!ready.empty()) {
    const SystemId id = *ready.begin();
    ready.erase(ready.begin());
    system_execution_order_.push_back(id);
    for (const SystemId next : adjacency[id]) {
      if (--indegree[next] == 0) ready.insert(next);
    }
  }

  if (system_execution_order_.size() != count) {
    const std::string names = CollectBlockedSystemNames(systems_, indegree);
    Logger::Error("Registry: system ordering constraints form a cycle between: " + names);
    throw std::runtime_error("Registry: system ordering cycle between: " + names);
  }

  simulation_execution_order_.clear();
  presentation_execution_order_.clear();
  for (const SystemId id : system_execution_order_) {
    if (systems_[id].phase == SystemPhase::Presentation) {
      presentation_execution_order_.push_back(id);
    } else {
      simulation_execution_order_.push_back(id);
    }
  }
  system_order_dirty_ = false;
}

void Registry::EnsureExecutionOrder() {
  if (system_order_dirty_ || system_execution_order_.size() != systems_.size()) {
    RebuildExecutionOrder();
  }
}

void Registry::SetSystemTimingEnabled(const bool enabled) {
  system_timing_enabled_ = enabled;
  if (!enabled) {
    system_timings_ns_.clear();
    flush_timing_ns_ = 0;
    last_frame_sim_steps_ = 0;
  } else if (system_timings_ns_.size() != systems_.size()) {
    system_timings_ns_.resize(systems_.size(), 0);
  }
}

void Registry::BeginFrameSystemTimings() {
  if (!system_timing_enabled_) {
    return;
  }
  if (system_timings_ns_.size() != systems_.size()) {
    system_timings_ns_.assign(systems_.size(), 0);
  } else {
    std::ranges::fill(system_timings_ns_, 0);
  }
  flush_timing_ns_ = 0;
  last_frame_sim_steps_ = 0;
}

void Registry::Update(const float deltaTime) {
  PROFILE_NAMED_SCOPE("Registry::Update (total)");
  BeginFrameSystemTimings();
  UpdateSimulation(deltaTime);
  UpdatePresentation(deltaTime);
}

void Registry::UpdateSimulation(const float simDt) {
  PROFILE_NAMED_SCOPE("Registry::UpdateSimulation");
  EnsureExecutionOrder();
  UpdatePhase(simulation_execution_order_, simDt, /*isSimulation=*/true);
}

void Registry::UpdatePresentation(const float frameDt) {
  PROFILE_NAMED_SCOPE("Registry::UpdatePresentation");
  EnsureExecutionOrder();
  UpdatePhase(presentation_execution_order_, frameDt, /*isSimulation=*/false);
}

void Registry::UpdatePhase(const std::vector<SystemId>& order, const float deltaTime, const bool isSimulation) {
  delta_time_ = deltaTime;
  if (system_timing_enabled_) {
    if (isSimulation) {
      ++last_frame_sim_steps_;
    }
    UpdatePhaseTimed(order);
    return;
  }
  for (const SystemId id : order) {
#ifdef OCTARINE_PROFILING
    ACCUMULATE_PROFILE_SCOPE(systems_[id].GetName());
    PROFILE_NAMED_SCOPE(systems_[id].GetName());
#endif
    systems_[id].Update(*this);
  }
  FlushPendingDestruction();
}

void Registry::UpdatePhaseTimed(const std::vector<SystemId>& order) {
  using Clock = std::chrono::steady_clock;
  if (system_timings_ns_.size() != systems_.size()) {
    system_timings_ns_.resize(systems_.size(), 0);
  }
  for (const SystemId id : order) {
#ifdef OCTARINE_PROFILING
    ACCUMULATE_PROFILE_SCOPE(systems_[id].GetName());
    PROFILE_NAMED_SCOPE(systems_[id].GetName());
#endif
    const auto start = Clock::now();
    systems_[id].Update(*this);
    const auto elapsedNs =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    if (system_timing_enabled_ && id < system_timings_ns_.size()) {
      system_timings_ns_[id] += elapsedNs;
    }
  }
  const auto flushStart = Clock::now();
  FlushPendingDestruction();
  const auto flushNs = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - flushStart).count());
  if (system_timing_enabled_) {
    flush_timing_ns_ += flushNs;
  }
}

void Registry::FlushPendingDestruction() {
  if (pending_blams_.empty() && pending_despawns_.empty()) {
    return;
  }
  PROFILE_NAMED_SCOPE("Registry::Update (pending blam/despawn)");
  flush_blams_scratch_.swap(pending_blams_);
  flush_despawns_scratch_.swap(pending_despawns_);
  pending_blams_.clear();
  pending_despawns_.clear();

  for (const Entity entity : flush_blams_scratch_) {
    const std::uint32_t id = entity.GetId();
    if (id < pending_blam_seen_.size()) {
      pending_blam_seen_[id] = kInvalidEntityID;
    }
  }
  for (const Entity entity : flush_despawns_scratch_) {
    const std::uint32_t id = entity.GetId();
    if (id < pending_despawn_seen_.size()) {
      pending_despawn_seen_[id] = kInvalidEntityID;
    }
  }

  for (const Entity entity : flush_blams_scratch_) {
    if (!IsAlive(entity)) continue;
    BlamEntity(entity);
  }

  // Route pooled entities into free list; blam non-pooled entities.
  if (!flush_despawns_scratch_.empty()) {
    FlushDespawns(flush_despawns_scratch_);
  }
}

void Registry::FlushDespawns(const std::vector<Entity>& despawns) {
  auto* pool = TryGet<EntityPoolManager>();
  for (const Entity entity : despawns) {
    if (!IsAlive(entity)) continue;
    if (pool && HasTag<PoolableTag>(entity) && pool->TryPark(*this, entity)) {
      continue;
    }
    BlamEntity(entity);
  }
}

Entity Registry::CreateEntity() {
  const Entity entity = entity_manager_->CreateEntity();
  const auto entityLocation = root_archetype_->AddEntity(entity);
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size()) {
    entity_locations_.resize(id + 1, EntityLocation{nullptr, 0, 0});
  }
  entity_locations_[id] = entityLocation;
  ++user_entity_count_;
  ++structural_epoch_;
  PromoteToActive(entity_locations_[id]);
  return entity;
}

Entity Registry::CreateInternalEntity() {
  const Entity entity = entity_manager_->CreateEntity();
  internal_entity_ids_.insert(entity.GetId());
  return entity;
}

bool Registry::DetachFromParent(const Entity entity) {
  if (child_to_parent_.empty()) return false;
  const auto parentIt = child_to_parent_.find(entity.id);
  if (parentIt == child_to_parent_.end()) return false;
  if (const auto p = parent_to_children_.find(parentIt->second.id); p != parent_to_children_.end()) {
    std::erase(p->second, entity.id);
    if (p->second.empty()) parent_to_children_.erase(p);
  }
  child_to_parent_.erase(parentIt);
  return true;
}

bool Registry::CollectCascadeSubtree(const Entity root, std::vector<Entity>& outOrder) {
  if (parent_to_children_.empty() || !parent_to_children_.contains(root.id)) return false;
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity current = stack.back();
    stack.pop_back();
    outOrder.push_back(current);
    const auto childIt = parent_to_children_.find(current.id);
    if (childIt == parent_to_children_.end()) continue;
    for (const EntityID childId : childIt->second) {
      child_to_parent_.erase(childId);
      stack.emplace_back(childId);
    }
    parent_to_children_.erase(childIt);
  }
  return true;
}

bool Registry::IsValidPairEndpoint(const Entity entity) const {
  const std::uint32_t id = entity.GetId();
  return internal_entity_ids_.contains(id) ? entity_manager_->IsValid(entity) : IsAlive(entity);
}

void Registry::CleanupAuthoredPairs(const Entity entity) {
  if (pairs_.empty()) return;
  const auto it = pairs_.find(entity.id);
  if (it == pairs_.end()) return;
  for (const EcsId pairId : it->second) {
    const Pair p(pairId);
    if (const auto revIt = target_to_pair_authors_.find(p.GetTarget()); revIt != target_to_pair_authors_.end()) {
      revIt->second.erase(entity.id);
      if (revIt->second.empty()) target_to_pair_authors_.erase(revIt);
    }
    if (const auto relIt = rel_to_pair_authors_.find(p.GetRelationship()); relIt != rel_to_pair_authors_.end()) {
      relIt->second.erase(entity.id);
      if (relIt->second.empty()) rel_to_pair_authors_.erase(relIt);
    }
  }
  pairs_.erase(it);
}

namespace {

using PairReverseIndex = std::unordered_map<std::uint32_t, std::unordered_set<EntityID>>;

void EraseAuthorFromReverseIndex(PairReverseIndex& index, const std::uint32_t key, const EntityID authorId) {
  if (const auto it = index.find(key); it != index.end()) {
    it->second.erase(authorId);
    if (it->second.empty()) index.erase(it);
  }
}

void LinkAddArchetypeEdge(Archetype* oldArchetype, const ComponentID componentId, Archetype* newArchetype) {
  newArchetype->edges.insert(std::make_pair(componentId, ArchetypeEdge{nullptr, oldArchetype}));
  if (const auto it = oldArchetype->edges.find(componentId); it != oldArchetype->edges.end()) {
    it->second.add = newArchetype;
  } else {
    oldArchetype->edges.insert(std::make_pair(componentId, ArchetypeEdge{newArchetype, nullptr}));
  }
}

template <typename MatchFn, typename SecondaryKeyFn>
void CleanupPairsByEndpoint(const std::uint32_t endpointId, PairReverseIndex& primaryIndex,
                            PairReverseIndex& secondaryIndex,
                            std::unordered_map<EntityID, std::unordered_set<EcsId>>& pairs,
                            const MatchFn& matchesEndpoint, const SecondaryKeyFn& getSecondaryKey) {
  if (primaryIndex.empty()) return;
  const auto revIt = primaryIndex.find(endpointId);
  if (revIt == primaryIndex.end()) return;
  const auto authors = std::move(revIt->second);
  primaryIndex.erase(revIt);
  for (const EntityID authorId : authors) {
    const auto pIt = pairs.find(authorId);
    if (pIt == pairs.end()) continue;
    std::vector<std::uint32_t> removedSecondary;
    std::erase_if(pIt->second, [&](const EcsId p) {
      if (!matchesEndpoint(Pair(p))) return false;
      removedSecondary.push_back(getSecondaryKey(Pair(p)));
      return true;
    });
    for (const std::uint32_t secKey : removedSecondary) {
      const bool stillPresent =
          std::ranges::any_of(pIt->second, [&](const EcsId p) { return getSecondaryKey(Pair(p)) == secKey; });
      if (!stillPresent) {
        EraseAuthorFromReverseIndex(secondaryIndex, secKey, authorId);
      }
    }
    if (pIt->second.empty()) pairs.erase(pIt);
  }
}

}  // namespace

void Registry::CleanupTargetedPairs(const Entity entity) {
  const auto targetId = entity.GetId();
  CleanupPairsByEndpoint(
      targetId, target_to_pair_authors_, rel_to_pair_authors_, pairs_,
      [targetId](const Pair p) { return p.GetTarget() == targetId; }, [](const Pair p) { return p.GetRelationship(); });
}

void Registry::CleanupRelationshipPairs(const Entity entity) {
  const auto relId = entity.GetId();
  CleanupPairsByEndpoint(
      relId, rel_to_pair_authors_, target_to_pair_authors_, pairs_,
      [relId](const Pair p) { return p.GetRelationship() == relId; }, [](const Pair p) { return p.GetTarget(); });
}

void Registry::BlamSingleEntity(const Entity entity) {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    return;
  }

  const EntityLocation removedLocation = entity_locations_[id];
  removedLocation.archetype->RemoveEntity(
      removedLocation, [&](const Entity swapped, const size_t chunkIdx, const size_t idxInChunk) {
        assert(entity_manager_->IsValid(swapped));
        assert(chunkIdx < removedLocation.archetype->GetChunkCount());
        entity_locations_[swapped.GetId()] = EntityLocation{removedLocation.archetype, chunkIdx, idxInChunk};
      });
  entity_manager_->BlamEntity(entity);
  entity_locations_[id] = EntityLocation{nullptr, 0, 0};
  ++structural_epoch_;
  if (id < pending_blam_seen_.size()) {
    pending_blam_seen_[id] = kInvalidEntityID;
  }
  if (id < pending_despawn_seen_.size()) {
    pending_despawn_seen_[id] = kInvalidEntityID;
  }
  if (internal_entity_ids_.erase(id) == 0 && user_entity_count_ > 0) {
    --user_entity_count_;
  }

  CleanupAuthoredPairs(entity);
  CleanupTargetedPairs(entity);
  CleanupRelationshipPairs(entity);
}

void Registry::BlamEntity(const Entity entity) {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    Logger::Warn("Could not find entity with ID: " + std::to_string(entity.id) + " to blam");
    return;
  }

  const bool detached = DetachFromParent(entity);
  std::vector<Entity> subtree;
  const bool hasSubtree = CollectCascadeSubtree(entity, subtree);
  if (detached || hasSubtree) {
    ++hierarchy_generation_;
  }

  if (hasSubtree) {
    for (const Entity node : subtree | std::views::reverse) {
      BlamSingleEntity(node);
    }
  } else {
    BlamSingleEntity(entity);
  }
}

void Registry::ClearUserEntities() {
  ++clear_user_entities_generation_;
  pending_blams_.clear();
  std::ranges::fill(pending_blam_seen_, kInvalidEntityID);
  pending_despawns_.clear();
  std::ranges::fill(pending_despawn_seen_, kInvalidEntityID);

  const auto entities = GetUserEntities();
  for (const auto entity : entities) {
    if (!IsAlive(entity)) continue;
    BlamEntity(entity);
  }
}

std::vector<Entity> Registry::GetUserEntities() const {
  std::vector<Entity> entities;
  entities.reserve(user_entity_count_);
  for (std::uint32_t id = 0; id < entity_locations_.size(); ++id) {
    if (entity_locations_[id].archetype != nullptr && !internal_entity_ids_.contains(id)) {
      // Retrieve full entity with generation from archetype.
      const auto location = entity_locations_[id];
      const Entity entity = location.archetype->GetEntity(location.chunkIndex, location.indexInChunk);
      entities.push_back(entity);
    }
  }
  return entities;
}

std::vector<Archetype*> Registry::GetMatchingArchetypes(const ArchetypeType& type) const {
  ACCUMULATE_PROFILE_SCOPE("Registry::GetMatchingArchetypes");
  if (type.empty()) {
    return {};
  }

  const ArchetypeList* smallest = nullptr;
  for (const ComponentID id : type) {
    const auto it = component_index_.find(id);
    if (it == component_index_.end()) {
      return {};
    }
    if (smallest == nullptr || it->second.size() < smallest->size()) {
      smallest = &it->second;
    }
  }

  std::vector<Archetype*> matching_archetypes;
  matching_archetypes.reserve(smallest->size());

  for (const ArchetypeID aid : *smallest) {
    const auto archIt = archetypes_.find(aid);
    if (archIt == archetypes_.end()) {
      continue;
    }
    if (MatchesType(*archIt->second, type)) {
      matching_archetypes.push_back(archIt->second.get());
    }
  }

  return matching_archetypes;
}

bool Registry::MatchesType(const Archetype& archetype, const ArchetypeType& type) {
  const auto& archetypeType = archetype.type();

  // Both `type` and `archetypeType` are sorted ascending; two-pointer superset check.
  size_t i = 0;
  size_t j = 0;
  while (i < type.size() && j < archetypeType.size()) {
    if (type[i] == archetypeType[j]) {
      ++i;
      ++j;
    } else if (archetypeType[j] < type[i]) {
      ++j;
    } else {
      break;
    }
  }
  return i == type.size();
}

EntityLocation Registry::TransitionAddComponent(const Entity entity, const ComponentID componentId,
                                                bool* outShouldPromote) {
  if (outShouldPromote) *outShouldPromote = false;
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    Logger::Warn("TransitionAddComponent called on missing entity " + std::to_string(entity.id));
    return {nullptr, 0, 0};
  }
  const EntityLocation oldLocation = entity_locations_[id];
  if (oldLocation.archetype->HasComponent(componentId)) {
    return oldLocation;
  }
  const bool wasActive =
      oldLocation.indexInChunk < oldLocation.archetype->GetActiveCountInChunk(oldLocation.chunkIndex);

  PROFILE_COUNTER_ADD("Archetype: Transition Add", 1);
  Archetype* newArchetype = nullptr;
  if (const auto it = oldLocation.archetype->edges.find(componentId);
      it != oldLocation.archetype->edges.end() && it->second.add != nullptr) {
    newArchetype = it->second.add;
  } else {
    newArchetype = GetOrCreateArchetype(oldLocation.archetype->type(), componentId);
    LinkAddArchetypeEdge(oldLocation.archetype, componentId, newArchetype);
  }

  const EntityLocation newLocation = newArchetype->AddEntity(entity);
  newArchetype->CopyComponents(oldLocation, newLocation);

  oldLocation.archetype->RemoveEntity(
      oldLocation, [&](const Entity swapped, const size_t chunkIdx, const size_t idxInChunk) {
        assert(entity_manager_->IsValid(swapped));
        assert(chunkIdx < oldLocation.archetype->GetChunkCount());
        entity_locations_[swapped.GetId()] = EntityLocation{oldLocation.archetype, chunkIdx, idxInChunk};
      });
  entity_locations_[id] = newLocation;
  ++structural_epoch_;
  if (outShouldPromote != nullptr) {
    *outShouldPromote = wasActive;
  } else if (wasActive) {
    PromoteToActive(entity_locations_[id]);
  }
  return entity_locations_[id];
}

EntityLocation Registry::TransitionRemoveComponent(const Entity entity, const ComponentID componentId) {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    Logger::Warn("TransitionRemoveComponent called on missing entity " + std::to_string(entity.id));
    return {nullptr, 0, 0};
  }
  const EntityLocation oldLocation = entity_locations_[id];
  if (!oldLocation.archetype->HasComponent(componentId)) {
    return oldLocation;
  }
  const bool wasActive =
      oldLocation.indexInChunk < oldLocation.archetype->GetActiveCountInChunk(oldLocation.chunkIndex);

  PROFILE_COUNTER_ADD("Archetype: Transition Remove", 1);
  Archetype* newArchetype = nullptr;
  auto it = oldLocation.archetype->edges.find(componentId);
  if (it != oldLocation.archetype->edges.end() && it->second.remove != nullptr) {
    newArchetype = it->second.remove;
  } else {
    newArchetype = GetOrCreateArchetypeRemove(oldLocation.archetype->type(), componentId);

    newArchetype->edges.insert(std::make_pair(componentId, ArchetypeEdge{oldLocation.archetype, nullptr}));
    if (it != oldLocation.archetype->edges.end()) {
      it->second.remove = newArchetype;
    } else {
      oldLocation.archetype->edges.insert(std::make_pair(componentId, ArchetypeEdge{nullptr, newArchetype}));
    }
  }

  const EntityLocation newLocation = newArchetype->AddEntity(entity);
  newArchetype->CopyComponents(oldLocation, newLocation);

  oldLocation.archetype->RemoveEntity(
      oldLocation, [&](const Entity swapped, const size_t chunkIdx, const size_t idxInChunk) {
        assert(entity_manager_->IsValid(swapped));
        assert(chunkIdx < oldLocation.archetype->GetChunkCount());
        entity_locations_[swapped.GetId()] = EntityLocation{oldLocation.archetype, chunkIdx, idxInChunk};
      });
  entity_locations_[id] = newLocation;
  ++structural_epoch_;
  if (wasActive) {
    PromoteToActive(entity_locations_[id]);
  }
  return entity_locations_[id];
}

void Registry::PromoteToActive(const EntityLocation& location) {
  if (!location.archetype) return;
  const EntityLocation oldLocation = location;
  // Activate is no-op-equivalent when the slot is already at the active boundary (no swap, just
  // ++active_count). When the chunk has an inactive tail, this swaps the new entity past it.
  const auto result = oldLocation.archetype->Activate(oldLocation);
  // Patch entity_locations_ for both the entity that just became active and (if the boundary
  // was occupied by an inactive entity) the displaced inactive entity now sitting at `oldLocation`.
  const Entity activated = oldLocation.archetype->GetEntity(oldLocation.chunkIndex, result.newSlot);
  entity_locations_[activated.GetId()] = EntityLocation{oldLocation.archetype, oldLocation.chunkIndex, result.newSlot};
  if (result.displaced) {
    entity_locations_[result.displaced->GetId()] = oldLocation;
  }
}

void Registry::Activate(const Entity entity) {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    return;
  }
  const EntityLocation oldLocation = entity_locations_[id];
  // Already in the active prefix? Nothing to do.
  if (oldLocation.indexInChunk < oldLocation.archetype->GetActiveCountInChunk(oldLocation.chunkIndex)) {
    return;
  }
  const auto result = oldLocation.archetype->Activate(oldLocation);
  entity_locations_[id] = EntityLocation{oldLocation.archetype, oldLocation.chunkIndex, result.newSlot};
  if (result.displaced) {
    entity_locations_[result.displaced->GetId()] = oldLocation;
  }
  ++structural_epoch_;
}

void Registry::Deactivate(const Entity entity) {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_locations_[id].archetype || !entity_manager_->IsValid(entity)) {
    return;
  }
  const EntityLocation oldLocation = entity_locations_[id];
  // Already in the inactive tail? Nothing to do.
  if (oldLocation.indexInChunk >= oldLocation.archetype->GetActiveCountInChunk(oldLocation.chunkIndex)) {
    return;
  }
  const auto result = oldLocation.archetype->Deactivate(oldLocation);
  entity_locations_[id] = EntityLocation{oldLocation.archetype, oldLocation.chunkIndex, result.newSlot};
  if (result.displaced) {
    entity_locations_[result.displaced->GetId()] = oldLocation;
  }
  ++structural_epoch_;
}

bool Registry::IsActive(const Entity entity) const {
  const std::uint32_t id = entity.GetId();
  if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
    return false;
  }
  const auto& loc = entity_locations_[id];
  return loc.indexInChunk < loc.archetype->GetActiveCountInChunk(loc.chunkIndex);
}

Archetype* Registry::FindExactArchetype(std::span<const ComponentID> componentIDs) const {
  // Narrow search using the least frequent component in the set.
  const ArchetypeList* smallest = nullptr;
  for (const ComponentID id : componentIDs) {
    const auto it = component_index_.find(id);
    if (it == component_index_.end()) {
      return nullptr;
    }
    if (smallest == nullptr || it->second.size() < smallest->size()) {
      smallest = &it->second;
    }
  }
  if (!smallest) return nullptr;

  for (const auto archetypeId : *smallest) {
    const auto archetype = archetypes_.find(archetypeId);
    if (archetype != archetypes_.end() && std::ranges::equal(archetype->second->type(), componentIDs)) {
      return archetype->second.get();
    }
  }
  return nullptr;
}

Archetype* Registry::FindExactArchetype(const std::vector<ComponentID>& componentIDs) const {
  return FindExactArchetype(std::span<const ComponentID>(componentIDs.data(), componentIDs.size()));
}

Archetype* Registry::RegisterNewArchetype(std::span<const ComponentID> componentIDs) {
  std::vector<ComponentInfo> componentInfos;
  componentInfos.reserve(componentIDs.size());
  for (const auto& id : componentIDs) {
    componentInfos.push_back(component_registry_->GetInfo(id));
  }

  auto newArchetype = std::make_unique<Archetype>(std::move(componentInfos));
  Archetype* newArchetypePtr = newArchetype.get();
  const auto newArchetypeId = newArchetype->GetID();
  archetypes_.emplace(newArchetypeId, std::move(newArchetype));
  // Keep generation and log in lockstep for incremental query matching.
  ++archetype_generation_;
  archetype_log_.push_back(newArchetypePtr);

  for (const ComponentID id : newArchetypePtr->type()) {
    auto& list = component_index_[id];
    if (std::ranges::find(list, newArchetypeId) == list.end()) {
      list.push_back(newArchetypeId);
    }
  }

  return newArchetypePtr;
}

Archetype* Registry::RegisterNewArchetype(const std::vector<ComponentID>& componentIDs) {
  return RegisterNewArchetype(std::span<const ComponentID>(componentIDs.data(), componentIDs.size()));
}

Archetype* Registry::GetOrCreateArchetypeFromSpan(std::span<const ComponentID> componentIDs) {
  if (componentIDs.empty()) {
    return root_archetype_.get();
  }
  if (Archetype* existing = FindExactArchetype(componentIDs)) {
    return existing;
  }
  return RegisterNewArchetype(componentIDs);
}

Archetype* Registry::GetOrCreateArchetype(std::vector<ComponentID> componentIDs, const ComponentID newComponentId) {
  componentIDs.push_back(newComponentId);
  std::ranges::sort(componentIDs);

  return GetOrCreateArchetypeFromSpan(componentIDs);
}

Archetype* Registry::GetOrCreateArchetypeRemove(std::vector<ComponentID> componentIDs,
                                                const ComponentID removeComponentId) {
  std::erase(componentIDs, removeComponentId);
  std::ranges::sort(componentIDs);

  return GetOrCreateArchetypeFromSpan(componentIDs);
}

Archetype* Registry::GetOrCreateArchetypeFromSet(std::vector<ComponentID> componentIDs) {
  std::ranges::sort(componentIDs);
  componentIDs.erase(std::ranges::unique(componentIDs).begin(), componentIDs.end());

  return GetOrCreateArchetypeFromSpan(componentIDs);
}

void Registry::AddPair(const Entity entity, const Entity relationship, const Entity target) {
  if (!IsAlive(entity)) {
    Logger::Warn("Registry::AddPair: entity " + std::to_string(entity.id) + " is not alive");
    return;
  }
  if (!IsValidPairEndpoint(target)) {
    Logger::Warn("Registry::AddPair: target " + std::to_string(target.id) + " is not alive");
    return;
  }
  if (!IsValidPairEndpoint(relationship)) {
    Logger::Warn("Registry::AddPair: relationship " + std::to_string(relationship.id) + " is not valid");
    return;
  }
  const std::uint32_t relId = relationship.GetId();
  const std::uint32_t targetId = target.GetId();
  const EcsId pairId = (static_cast<EcsId>(relId) << kPairRelationshipOffset) | static_cast<EcsId>(targetId);
  if (pairs_[entity.id].insert(pairId).second) {
    target_to_pair_authors_[targetId].insert(entity.id);
    rel_to_pair_authors_[relId].insert(entity.id);
  }
}

void Registry::RemovePair(const Entity entity, const Entity relationship, const Entity target) {
  if (!IsAlive(entity) || !IsValidPairEndpoint(relationship) || !IsValidPairEndpoint(target)) return;
  const auto it = pairs_.find(entity.id);
  if (it == pairs_.end()) return;
  const std::uint32_t relId = relationship.GetId();
  const std::uint32_t targetId = target.GetId();
  const EcsId pairId = (static_cast<EcsId>(relId) << kPairRelationshipOffset) | static_cast<EcsId>(targetId);
  if (it->second.erase(pairId) == 0) return;

  const bool stillTargetsId =
      std::ranges::any_of(it->second, [targetId](const EcsId p) { return Pair(p).GetTarget() == targetId; });
  const bool stillUsesRelId =
      std::ranges::any_of(it->second, [relId](const EcsId p) { return Pair(p).GetRelationship() == relId; });
  if (it->second.empty()) {
    pairs_.erase(it);
  }
  if (!stillTargetsId) {
    EraseAuthorFromReverseIndex(target_to_pair_authors_, targetId, entity.id);
  }
  if (!stillUsesRelId) {
    EraseAuthorFromReverseIndex(rel_to_pair_authors_, relId, entity.id);
  }
}

bool Registry::HasPair(const Entity entity, const Entity relationship, const Entity target) {
  if (!IsAlive(entity) || !IsValidPairEndpoint(relationship) || !IsValidPairEndpoint(target)) return false;
  const auto it = pairs_.find(entity.id);
  if (it == pairs_.end()) return false;
  const EcsId pairId =
      (static_cast<EcsId>(relationship.GetId()) << kPairRelationshipOffset) | static_cast<EcsId>(target.GetId());
  return it->second.contains(pairId);
}

bool Registry::WouldCreateHierarchyCycle(const Entity child, const Entity parent) const {
  if (child == parent) return true;
  Entity current = parent;
  size_t steps = 0;
  const size_t maxSteps = child_to_parent_.size() + 1;
  while (steps++ <= maxSteps) {
    const auto it = child_to_parent_.find(current.id);
    if (it == child_to_parent_.end()) return false;
    if (it->second == child) return true;
    current = it->second;
  }
  return true;
}

void Registry::SetParent(const Entity child, const Entity parent) {
  if (!IsAlive(child) || !IsAlive(parent)) {
    Logger::Warn("Registry::SetParent: child " + std::to_string(child.id) + " or parent " + std::to_string(parent.id) +
                 " is not alive");
    return;
  }
  if (WouldCreateHierarchyCycle(child, parent)) {
    Logger::Warn("Registry::SetParent: cycle detected between child " + std::to_string(child.id) + " and parent " +
                 std::to_string(parent.id));
    return;
  }
  const Entity childOf = ChildOfEntity();
  // Detach previous parent, if any.
  if (const auto it = child_to_parent_.find(child.id); it != child_to_parent_.end()) {
    const Entity oldParent = it->second;
    if (const auto p = parent_to_children_.find(oldParent.id); p != parent_to_children_.end()) {
      std::erase(p->second, child.id);
      if (p->second.empty()) parent_to_children_.erase(p);
    }
    RemovePair(child, childOf, oldParent);
  }
  child_to_parent_[child.id] = parent;
  auto& children = parent_to_children_[parent.id];
  if (std::ranges::find(children, child.id) == children.end()) {
    children.push_back(child.id);
  }
  ++hierarchy_generation_;

  // Also insert relationship pair for generic pair queries.
  AddPair(child, childOf, parent);
}

void Registry::DetachRelationshipsForPool(const Entity entity) {
  if (!IsAlive(entity)) return;
  bool hierarchyChanged = DetachFromParent(entity);
  if (const auto childIt = parent_to_children_.find(entity.id); childIt != parent_to_children_.end()) {
    for (const EntityID childId : childIt->second) {
      child_to_parent_.erase(childId);
    }
    parent_to_children_.erase(childIt);
    hierarchyChanged = true;
  }
  if (hierarchyChanged) {
    ++hierarchy_generation_;
  }
  CleanupAuthoredPairs(entity);
  CleanupTargetedPairs(entity);
  CleanupRelationshipPairs(entity);
}

void Registry::ReorderChildren(const Entity parent, const std::span<const Entity> orderedChildren) {
  const auto it = parent_to_children_.find(parent.id);
  if (it == parent_to_children_.end() || orderedChildren.empty()) return;

  auto& existing = it->second;
  if (existing.size() <= 1) return;

  std::vector<EntityID> reordered;
  reordered.reserve(existing.size());
  for (const Entity candidate : orderedChildren) {
    const bool belongs = std::ranges::find(existing, candidate.id) != existing.end();
    const bool alreadyAdded = std::ranges::find(reordered, candidate.id) != reordered.end();
    if (belongs && !alreadyAdded) {
      reordered.push_back(candidate.id);
    }
  }
  for (const EntityID id : existing) {
    if (std::ranges::find(reordered, id) == reordered.end()) {
      reordered.push_back(id);
    }
  }
  if (reordered != existing) {
    existing = std::move(reordered);
    ++hierarchy_generation_;
  }
}

std::optional<Entity> Registry::GetParent(const Entity child) const {
  const auto it = child_to_parent_.find(child.id);
  if (it == child_to_parent_.end()) return std::nullopt;
  return it->second;
}

std::vector<Entity> Registry::GetChildren(const Entity parent) const {
  std::vector<Entity> children;
  const auto it = parent_to_children_.find(parent.id);
  if (it == parent_to_children_.end()) return children;
  children.reserve(it->second.size());
  for (const EntityID id : it->second) {
    children.emplace_back(id);
  }
  return children;
}

void CommandBuffer::Playback(Registry* registry) const {
  PROFILE_NAMED_SCOPE("CommandBuffer::Playback");
  auto& chan = state_->commands;
  const size_t total = std::min(chan.count.load(std::memory_order_acquire), chan.buffer.size());
  auto& cmdScratch = state_->commands_scratch;
  cmdScratch.clear();
  cmdScratch.reserve(total + chan.overflow_buffer.size());
  for (size_t i = 0; i < total; ++i) {
    cmdScratch.push_back(chan.buffer[i]);
  }
  for (const EntityCommand& cmd : chan.overflow_buffer) {
    cmdScratch.push_back(cmd);
  }
  chan.Clear();

  std::ranges::sort(cmdScratch, [](const EntityCommand& a, const EntityCommand& b) {
    if (a.entity.id != b.entity.id) return a.entity.id < b.entity.id;
    return a.sequence < b.sequence;
  });
  for (const EntityCommand& cmd : cmdScratch) {
    if (cmd.type == CommandType::Blam) {
      registry->QueueBlamEntity(cmd.entity);
    } else {
      registry->QueueDespawnEntity(cmd.entity);
    }
  }
  cmdScratch.clear();

  auto& deferred = state_->deferred;
  const size_t deferredTotal = std::min(deferred.count.load(std::memory_order_acquire), deferred.buffer.size());
  auto& defScratch = state_->deferred_scratch;
  defScratch.clear();
  defScratch.reserve(deferredTotal + deferred.overflow_buffer.size());
  for (size_t i = 0; i < deferredTotal; ++i) {
    defScratch.push_back(std::move(deferred.buffer[i]));
    deferred.buffer[i] = DeferredCommand{};
  }
  for (auto& cmd : deferred.overflow_buffer) {
    defScratch.push_back(std::move(cmd));
  }
  deferred.Clear();

  std::ranges::sort(defScratch, [](const DeferredCommand& a, const DeferredCommand& b) {
    if (a.entity.id != b.entity.id) return a.entity.id < b.entity.id;
    return a.sequence < b.sequence;
  });
  for (auto& cmd : defScratch) {
    if (cmd.fn) {
      cmd.fn(registry);
    }
  }
  defScratch.clear();
  state_->next_sequence.store(0, std::memory_order_relaxed);
}

namespace {

void ValidateEntityLocation(const EntityManager& entityManager, std::uint32_t id, const EntityLocation& loc) {
  if (loc.archetype == nullptr) return;
  const EntityGeneration gen = entityManager.GetGeneration(id);
  const Entity e(static_cast<EntityID>(id) | (static_cast<EntityID>(gen) << kEntityGenerationOffset));
  if (!entityManager.IsValid(e)) {
    throw std::runtime_error("ValidateInvariants failed: EntityLocation exists for invalidated entity id " +
                             std::to_string(id));
  }
  if (loc.chunkIndex >= loc.archetype->GetChunkCount()) {
    throw std::runtime_error("ValidateInvariants failed: chunkIndex " + std::to_string(loc.chunkIndex) +
                             " out of bounds for archetype on entity id " + std::to_string(id));
  }
  const size_t entityCount = loc.archetype->GetEntityCountInChunk(loc.chunkIndex);
  if (loc.indexInChunk >= entityCount) {
    throw std::runtime_error("ValidateInvariants failed: indexInChunk " + std::to_string(loc.indexInChunk) +
                             " >= entityCount " + std::to_string(entityCount) + " on entity id " + std::to_string(id));
  }
  const Entity actualEntity = loc.archetype->GetEntity(loc.chunkIndex, loc.indexInChunk);
  if (actualEntity != e) {
    throw std::runtime_error("ValidateInvariants failed: chunk slot holds entity " + std::to_string(actualEntity.id) +
                             " but expected " + std::to_string(e.id));
  }
}

void ValidateArchetypeChunks(ArchetypeID archId, const Archetype& arch) {
  const size_t chunkCount = arch.GetChunkCount();
  for (size_t c = 0; c < chunkCount; ++c) {
    const size_t active = arch.GetActiveCountInChunk(c);
    const size_t total = arch.GetEntityCountInChunk(c);
    if (active > total) {
      throw std::runtime_error("ValidateInvariants failed: active count " + std::to_string(active) + " > total count " +
                               std::to_string(total) + " in archetype " + std::to_string(archId) + " chunk " +
                               std::to_string(c));
    }
  }
}

}  // namespace

void Registry::ValidateInvariants() const {
  for (std::uint32_t id = 0; id < entity_locations_.size(); ++id) {
    ValidateEntityLocation(*entity_manager_, id, entity_locations_[id]);
  }

  for (const auto& [archId, archPtr] : archetypes_) {
    ValidateArchetypeChunks(archId, *archPtr);
  }
}

RegistryMemoryStats Registry::ComputeMemoryStats() const {
  RegistryMemoryStats stats;
  stats.archetypeCount = archetypes_.size();

  auto processArchetype = [&](const Archetype& arch) {
    const std::size_t chunks = arch.GetChunkCount();
    if (chunks == 0) return;
    const std::size_t entities = arch.GetEntityCount();
    stats.totalChunks += chunks;
    stats.totalSlotCapacity += chunks * arch.GetChunkCapacity();
    stats.occupiedSlots += entities;
    stats.activeSlots += arch.GetActiveCount();
    if (entities > 0) {
      ++stats.nonEmptyArchetypes;
    }
    std::size_t bytesPerEntity = sizeof(Entity);
    for (const auto& info : arch.component_infos()) {
      bytesPerEntity += info.size;
    }
    stats.payloadUsedBytes += bytesPerEntity * entities;
  };

  if (root_archetype_ && root_archetype_->GetChunkCount() > 0) {
    processArchetype(*root_archetype_);
    ++stats.archetypeCount;
  }

  for (const auto& [id, archPtr] : archetypes_) {
    if (archPtr) {
      processArchetype(*archPtr);
    }
  }

  stats.chunkArenaBytes = stats.totalChunks * kChunkSize;
  if (stats.totalSlotCapacity > 0) {
    stats.chunkFillPct =
        (static_cast<double>(stats.occupiedSlots) / static_cast<double>(stats.totalSlotCapacity)) * 100.0;
    stats.activeFillPct =
        (static_cast<double>(stats.activeSlots) / static_cast<double>(stats.totalSlotCapacity)) * 100.0;
  }
  if (stats.chunkArenaBytes > 0) {
    stats.byteUtilizationPct =
        (static_cast<double>(stats.payloadUsedBytes) / static_cast<double>(stats.chunkArenaBytes)) * 100.0;
  }
  return stats;
}
