#pragma once

#include <algorithm>
#include <any>
#include <array>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Component.h"
#include "Context.h"
#include "Entity.h"
#include "System.h"

template <typename... TComponents>
class ComponentQuery;

struct RegistryMemoryStats {
  double chunkFillPct = 0.0;        // occupiedSlots / totalSlotCapacity * 100
  double activeFillPct = 0.0;       // activeSlots / totalSlotCapacity * 100
  double byteUtilizationPct = 0.0;  // payloadUsedBytes / chunkArenaBytes * 100
  std::size_t archetypeCount = 0;
  std::size_t nonEmptyArchetypes = 0;
  std::size_t totalChunks = 0;
  std::size_t chunkArenaBytes = 0;  // totalChunks * kChunkSize (16 KB)
  std::size_t totalSlotCapacity = 0;
  std::size_t occupiedSlots = 0;
  std::size_t activeSlots = 0;
  std::size_t payloadUsedBytes = 0;
};

class ComponentRegistry {
 public:
  template <typename T>
  void RegisterComponent(const Entity& componentEntity) {
    static_assert(sizeof(T) <= (kUsableSpace - sizeof(Entity)),
                  "Component size exceeds maximum chunk capacity (16KB minus Entity header)");
    const ComponentID id = componentEntity.GetId();
    ComponentInfo info{id, typeid(T).name(), sizeof(T), alignof(T)};
    if constexpr (!std::is_trivially_copyable_v<T>) {
      if constexpr (std::is_move_constructible_v<T>) {
        info.move_construct = [](void* dst, void* src) { ::new (dst) T(std::move(*static_cast<T*>(src))); };
      } else {
        info.move_construct = [](void* dst, void* src) { std::memcpy(dst, src, sizeof(T)); };
      }
    }
    if constexpr (!std::is_trivially_destructible_v<T>) {
      info.destroy = [](void* ptr) { static_cast<T*>(ptr)->~T(); };
    }
    if constexpr (std::is_swappable_v<T>) {
      info.swap = [](void* a, void* b) {
        using std::swap;
        swap(*static_cast<T*>(a), *static_cast<T*>(b));
      };
    }
    auto [it, inserted] = component_infos_.try_emplace(id, std::move(info));
    if (!inserted && it->second.name != typeid(T).name()) {
      throw std::runtime_error("Component ID collision: " + it->second.name + " and " + typeid(T).name());
    }
  }

  // Registers a zero-sized tag component.
  void RegisterTag(const ComponentID id, const std::string& name) {
    ComponentInfo info{id, name, 0, 1};
    auto [it, inserted] = component_infos_.try_emplace(id, std::move(info));
    if (!inserted && it->second.name != name) {
      throw std::runtime_error("Tag ID collision: " + it->second.name + " and " + name);
    }
  }

  [[nodiscard]] const ComponentInfo& GetInfo(const ComponentID id) const { return component_infos_.at(id); }

 private:
  std::unordered_map<ComponentID, ComponentInfo> component_infos_;
};

class Registry {
 public:
  template <typename... TComponents>
  friend class ComponentQuery;

  using ArchetypeList = std::vector<ArchetypeID>;

  Registry() : root_archetype_(std::make_unique<Archetype>(std::vector<ComponentInfo>{}, true)) {
    entity_manager_ = std::make_unique<EntityManager>();
    component_registry_ = std::make_unique<ComponentRegistry>();
  }

  ~Registry() {
    // Destroy entity archetypes (and non-trivial component payloads) before systems and singletons.
    archetypes_.clear();
    root_archetype_.reset();
  }

  Registry(Registry&&) noexcept = default;
  Registry& operator=(Registry&&) noexcept = default;
  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  void Update(float deltaTime);
  void UpdateSimulation(float simDt);
  void UpdatePresentation(float frameDt);

  // Deep sanity checker for ECS data structures. Verifies entity generation integrity,
  // valid archetype pointers, and active/inactive partition bounds across all chunks.
  // Throws std::runtime_error on any invariant failure.
  void ValidateInvariants() const;

  Entity CreateEntity();

  // Creates an entity populated with components in a single archetype transition.
  template <typename... TComponents>
  Entity CreateEntityWithBundle(TComponents&&... components) {
    static_assert(sizeof...(TComponents) > 0, "CreateEntityWithBundle requires at least one component");
    std::array<Entity, sizeof...(TComponents)> componentEntities{Component<std::decay_t<TComponents>>()...};
    std::array<ComponentID, sizeof...(TComponents)> ids{};
    for (size_t i = 0; i < sizeof...(TComponents); ++i) {
      ids[i] = componentEntities[i].GetId();
    }
    std::sort(ids.begin(), ids.end());
    const auto uniqueEnd = std::unique(ids.begin(), ids.end());
    const auto uniqueCount = static_cast<size_t>(std::distance(ids.begin(), uniqueEnd));

    Archetype* archetype = GetOrCreateArchetypeFromSpan(std::span<const ComponentID>(ids.data(), uniqueCount));

    const Entity entity = entity_manager_->CreateEntity();
    const auto location = archetype->AddEntity(entity);
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size()) {
      entity_locations_.resize(id + 1, EntityLocation{nullptr, 0, 0});
    }
    entity_locations_[id] = location;
    ++user_entity_count_;
    ++structural_epoch_;

    PlaceBundle(archetype, location, componentEntities, std::index_sequence_for<TComponents...>{},
                std::forward<TComponents>(components)...);
    PromoteToActive(location);
    return entity;
  }

  void BlamEntity(Entity entity);

  [[nodiscard]] std::uint64_t GetUserEntityCount() const { return user_entity_count_; }

  [[nodiscard]] bool IsPaused() const { return is_paused_; }
  void SetPaused(const bool paused) { is_paused_ = paused; }

  // Defers destruction until the end of Update; safe to call during system iteration.
  void QueueBlamEntity(const Entity entity) {
    if (!IsAlive(entity)) {
      return;
    }
    const std::uint32_t id = entity.GetId();
    if (id >= pending_blam_seen_.size()) {
      pending_blam_seen_.resize(std::max(entity_locations_.size(), static_cast<size_t>(id + 1)), kInvalidEntityID);
    }
    if (pending_blam_seen_[id] == entity.id) {
      return;
    }
    pending_blam_seen_[id] = entity.id;
    pending_blams_.push_back(entity);
  }

  // Defers despawn until the end of Update.
  void QueueDespawnEntity(const Entity entity) {
    if (!IsAlive(entity)) {
      return;
    }
    const std::uint32_t id = entity.GetId();
    if (id >= pending_despawn_seen_.size()) {
      pending_despawn_seen_.resize(std::max(entity_locations_.size(), static_cast<size_t>(id + 1)), kInvalidEntityID);
    }
    if (pending_despawn_seen_[id] == entity.id) {
      return;
    }
    pending_despawn_seen_[id] = entity.id;
    pending_despawns_.push_back(entity);
  }

  [[nodiscard]] bool IsAlive(const Entity entity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity)) return false;
    return entity_locations_[id].archetype != nullptr;
  }

  // Resolves an entity to its chunk slot. Returns null archetype if invalid.
  [[nodiscard]] EntityLocation GetEntityLocation(const Entity entity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity)) return EntityLocation{nullptr, 0, 0};
    return entity_locations_[id];
  }

  void ClearUserEntities();

  [[nodiscard]] std::uint64_t GetEntityCount() const { return entity_locations_.size(); }

  [[nodiscard]] std::size_t GetArchetypeCount() const { return archetypes_.size(); }

  [[nodiscard]] RegistryMemoryStats ComputeMemoryStats() const;

  // Opt-in wall-clock timing of each system inside Update(). Exists in every build type (unlike
  // the PROFILE_* macros, which compile out outside player-profile) so headless benchmarks and
  // agent tooling can attribute frame time per system. Off by default: one branch per phase.
  void SetSystemTimingEnabled(bool enabled);
  [[nodiscard]] bool IsSystemTimingEnabled() const { return system_timing_enabled_; }
  // Resets per-frame accumulated system/flush timings and simulation step count once at frame
  // start. One-branch no-op when system timing is disabled.
  void BeginFrameSystemTimings();
  // Accumulated frame duration per system, indexed by SystemId. Empty until timing is enabled.
  // Accumulates across multiple simulation substeps within one frame and zeroes on 0-step frames
  // when BeginFrameSystemTimings() is called at frame start.
  [[nodiscard]] const std::vector<std::uint64_t>& GetLastSystemTimingsNs() const { return system_timings_ns_; }
  // Accumulated frame duration of blam/despawn flushes across simulation substeps and presentation.
  [[nodiscard]] std::uint64_t GetLastFlushTimingNs() const { return flush_timing_ns_; }
  // Number of UpdateSimulation() substeps executed since the last BeginFrameSystemTimings() call.
  [[nodiscard]] std::uint32_t GetLastFrameSimSteps() const noexcept { return last_frame_sim_steps_; }
  [[nodiscard]] std::size_t GetSystemCount() const { return systems_.size(); }
  [[nodiscard]] const std::string& GetSystemName(const SystemId id) const { return systems_[id].GetName(); }

  [[nodiscard]] std::vector<Entity> GetUserEntities() const;

  // Returns the entity's current archetype ID, including active tags.
  [[nodiscard]] ArchetypeID GetArchetypeID(const Entity entity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
      throw std::runtime_error("GetArchetypeID called on a destroyed, stale, or never-allocated entity.");
    }
    return entity_locations_[id].archetype->GetID();
  }

  // Moves an entity between the active and inactive partitions of its chunk.
  void Activate(Entity entity);
  void Deactivate(Entity entity);
  void DetachRelationshipsForPool(Entity entity);

  [[nodiscard]] bool IsActive(Entity entity) const;

  // Component management
  template <typename T>
  Entity Component() {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      return family_to_entity_[family];
    }
    const auto entity = CreateInternalEntity();
    if (family >= family_to_entity_.size()) {
      family_to_entity_.resize(family + 1, Entity(static_cast<EcsId>(-1)));
    }
    family_to_entity_[family] = entity;
    component_registry_->RegisterComponent<T>(entity);
    return entity;
  }

  template <typename T>
  [[nodiscard]] Entity Component() const {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      return family_to_entity_[family];
    }
    throw std::runtime_error("Component type " + std::string(typeid(T).name()) +
                             " has not been used yet. Cannot get component.");
  }

  // Non-throwing equivalent of Component<T>() const. Returns nullopt when the type was never registered.
  template <typename T>
  [[nodiscard]] std::optional<Entity> TryComponent() const noexcept {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      return family_to_entity_[family];
    }
    return std::nullopt;
  }

  template <typename T>
  void AddComponent(const Entity entity, T component) {
    const Entity componentEntity = Component<T>();
    const std::uint32_t id = entity.GetId();
    // Re-add path: archetype already holds T. Assign over the live slot so the previous
    // value's destructor runs (placement-new would leak std::string / sol::table refs).
    if (id < entity_locations_.size() && entity_locations_[id].archetype != nullptr &&
        entity_manager_->IsValid(entity) && entity_locations_[id].archetype->HasComponent(componentEntity.GetId())) {
      GetComponent<T>(entity) = std::move(component);
      return;
    }
    bool shouldPromote = false;
    const EntityLocation newLocation = TransitionAddComponent(entity, componentEntity.GetId(), &shouldPromote);
    if (newLocation.archetype == nullptr) return;
    newLocation.archetype->AddComponent(newLocation, componentEntity, std::move(component));
    if (shouldPromote) {
      PromoteToActive(newLocation);
    }
  }

  template <typename T>
  void RemoveComponent(const Entity entity) {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      TransitionRemoveComponent(entity, family_to_entity_[family].GetId());
    }
  }

  template <typename T>
  [[nodiscard]] T& GetComponent(const Entity entity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
      throw std::runtime_error("Failed to get required component " + std::string(typeid(T).name()) + " for entity " +
                               std::to_string(entity.id));
    }
    const auto componentEntity = Component<T>();
    const auto [archetype, chunkIndex, indexInChunk] = entity_locations_[id];

    const auto compIdx = archetype->GetComponentIndex(componentEntity.GetId());
    if (compIdx == Archetype::kInvalidComponentIndex) {
      throw std::runtime_error("Failed to get required component " + std::string(typeid(T).name()) + " for entity " +
                               std::to_string(entity.id));
    }
    const auto componentArray = archetype->GetComponentArrayByIndex<T>(chunkIndex, compIdx);

    if (componentArray == nullptr) {
      throw std::runtime_error("Failed to get required component " + std::string(typeid(T).name()) + " for entity " +
                               std::to_string(entity.id));
    }

    return componentArray[indexInChunk];
  }

  template <typename T>
  [[nodiscard]] T* TryGetComponentPtr(const Entity entity) const noexcept {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
      return nullptr;
    }
    const auto componentEntity = TryComponent<T>();
    if (!componentEntity.has_value()) {
      return nullptr;
    }
    const auto [archetype, chunkIndex, indexInChunk] = entity_locations_[id];
    const auto compIdx = archetype->GetComponentIndex(componentEntity->GetId());
    if (compIdx == Archetype::kInvalidComponentIndex) {
      return nullptr;
    }
    auto* componentArray = archetype->GetComponentArrayByIndex<T>(chunkIndex, compIdx);
    return componentArray != nullptr ? &componentArray[indexInChunk] : nullptr;
  }

  template <typename T>
  [[nodiscard]] bool HasComponent(const Entity entity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
      return false;
    }
    const auto componentEntity = TryComponent<T>();
    if (!componentEntity.has_value()) return false;
    return entity_locations_[id].archetype->HasComponent(componentEntity->GetId());
  }

  [[nodiscard]] std::vector<Archetype*> GetMatchingArchetypes(const ArchetypeType& type) const;

  // Queries
  template <typename... TComponents>
  std::unique_ptr<ComponentQuery<TComponents...>> CreateQuery() {
    auto query = std::make_unique<ComponentQuery<TComponents...>>(this);
    query->Update();
    return query;
  }

  // System Management
  template <typename... TArgs, typename Func>
  SystemHandle<std::decay_t<Func>> RegisterSystem(Func&& func) {
    static_assert(
        sizeof...(TArgs) > 0,
        "RegisterSystem requires at least one queried component; use RegisterBulkSystem for custom-query systems");
    using StoredFunc = std::decay_t<Func>;
    struct SystemState {
      StoredFunc func;
      std::unique_ptr<ComponentQuery<TArgs...>> query;
    };
    auto state = std::make_shared<SystemState>(SystemState{std::forward<Func>(func), CreateQuery<TArgs...>()});

    RegisteredSystem sys;
    sys.name = PrettifyTypeName(typeid(StoredFunc).name());
    sys.update = [state](Registry& registry) {
      state->query->Update();
      Registry* regPtr = &registry;
      if constexpr (requires {
                      { state->func.Prepare(regPtr) } -> std::same_as<bool>;
                    }) {
        if (!state->func.Prepare(regPtr)) return;
      } else if constexpr (requires { state->func.Prepare(regPtr); }) {
        state->func.Prepare(regPtr);
      }
      // Pass by reference so captured state in the system lambda persists across invocations.
      state->query->ForEach(state->func);

      if constexpr (requires { state->func.GetCommandBuffer(); }) {
        state->func.GetCommandBuffer().Playback(regPtr);
      }
    };

    const SystemId id = systems_.size();
    systems_.push_back(std::move(sys));
    return SystemHandle<StoredFunc>(id, &state->func);
  }

  // Registers a system running per-entity callbacks in parallel across chunks on ThreadPool.
  // System types may opt into a custom serial cutoff via `static constexpr size_t kParallelSerialThreshold`.
  static constexpr size_t kDefaultParallelSerialThreshold = 8192;

  template <typename StoredFunc>
  static constexpr size_t DefaultParallelSerialThreshold() noexcept {
    if constexpr (requires { StoredFunc::kParallelSerialThreshold; }) {
      return static_cast<size_t>(StoredFunc::kParallelSerialThreshold);
    } else {
      return kDefaultParallelSerialThreshold;
    }
  }

  template <typename... TArgs, typename Func>
  SystemHandle<std::decay_t<Func>> RegisterParallelSystem(Func&& func) {
    return RegisterParallelSystem<TArgs...>(std::forward<Func>(func),
                                            DefaultParallelSerialThreshold<std::decay_t<Func>>());
  }

  template <typename... TArgs, typename Func>
  SystemHandle<std::decay_t<Func>> RegisterParallelSystem(Func&& func, const size_t serialBelowEntities) {
    using StoredFunc = std::decay_t<Func>;
    static_assert(
        std::is_invocable_v<StoredFunc, Entity, float, Internal::resolve_yield_t<TArgs>...> ||
            std::is_invocable_v<StoredFunc, Entity, Internal::resolve_yield_t<TArgs>...> ||
            std::is_invocable_v<StoredFunc, float, Internal::resolve_yield_t<TArgs>...> ||
            std::is_invocable_v<StoredFunc, Internal::resolve_yield_t<TArgs>...>,
        "RegisterParallelSystem func must match void(Entity, float, T&..., U*...), void(Entity, T&..., U*...), "
        "void(float, T&..., U*...), or void(T&..., U*...). "
        "ContextFacade signatures are not supported on the parallel path.");

    struct SystemState {
      StoredFunc func;
      std::unique_ptr<ComponentQuery<TArgs...>> query;
      size_t serialThreshold;
    };
    auto state = std::make_shared<SystemState>(
        SystemState{std::forward<Func>(func), CreateQuery<TArgs...>(), serialBelowEntities});

    RegisteredSystem sys;
    sys.name = PrettifyTypeName(typeid(StoredFunc).name());
    sys.update = [state](Registry& registry) {
      state->query->Update();
      const float dt = registry.DeltaTime();
      Registry* regPtr = &registry;

      if constexpr (requires {
                      { state->func.Prepare(regPtr) } -> std::same_as<bool>;
                    }) {
        if (!state->func.Prepare(regPtr)) return;
      } else if constexpr (requires { state->func.Prepare(regPtr); }) {
        state->func.Prepare(regPtr);
      }

      if constexpr (std::is_invocable_v<StoredFunc, Entity, float, Internal::resolve_yield_t<TArgs>...>) {
        state->query->ParallelForEach(
            [&](Entity entity, Internal::resolve_yield_t<TArgs>... args) { state->func(entity, dt, args...); },
            state->serialThreshold);
      } else if constexpr (std::is_invocable_v<StoredFunc, Entity, Internal::resolve_yield_t<TArgs>...>) {
        state->query->ParallelForEach(
            [&](Entity entity, Internal::resolve_yield_t<TArgs>... args) { state->func(entity, args...); },
            state->serialThreshold);
      } else if constexpr (std::is_invocable_v<StoredFunc, float, Internal::resolve_yield_t<TArgs>...>) {
        state->query->ParallelForEach([&](Internal::resolve_yield_t<TArgs>... args) { state->func(dt, args...); },
                                      state->serialThreshold);
      } else if constexpr (std::is_invocable_v<StoredFunc, Internal::resolve_yield_t<TArgs>...>) {
        state->query->ParallelForEach([&](Internal::resolve_yield_t<TArgs>... args) { state->func(args...); },
                                      state->serialThreshold);
      } else {
        static_assert(!std::is_same_v<StoredFunc, StoredFunc>, "RegisterParallelSystem func signature mismatch.");
      }

      if constexpr (requires { state->func.GetCommandBuffer(); }) {
        state->func.GetCommandBuffer().Playback(regPtr);
      }
    };

    const SystemId id = systems_.size();
    systems_.push_back(std::move(sys));
    return SystemHandle<StoredFunc>(id, &state->func);
  }

  // Registers a system invoked once per Update with a ContextFacade for registry access.
  template <typename... TArgs, typename Func>
  SystemHandle<std::decay_t<Func>> RegisterBulkSystem(Func&& func) {
    using StoredFunc = std::decay_t<Func>;
    struct SystemState {
      StoredFunc func;
      std::unique_ptr<ComponentQuery<TArgs...>> query;
    };
    auto state = std::make_shared<SystemState>(SystemState{std::forward<Func>(func), CreateQuery<TArgs...>()});

    RegisteredSystem sys;
    sys.name = PrettifyTypeName(typeid(StoredFunc).name());
    sys.update = [state](Registry& registry) {
      state->query->Update();
      Registry* registryPtr = &registry;
      const float dt = registry.DeltaTime();
      ContextFacade ctx(registryPtr, dt, nullptr, &Internal::BulkGetComponent);
      state->func(ctx);
    };

    const SystemId id = systems_.size();
    systems_.push_back(std::move(sys));
    return SystemHandle<StoredFunc>(id, &state->func);
  }

  // Builds execution-order constraints between registered systems:
  //   registry.Order(collision).After(transform);
  //   registry.Order(producer).Before(consumer);
  class OrderBuilder {
   public:
    OrderBuilder(Registry* registry, const SystemId id) : registry_(registry), id_(id) {}

    template <typename T>
    OrderBuilder& After(const SystemHandle<T>& other) {
      registry_->AddOrderEdge(other.Id(), id_);
      return *this;
    }

    OrderBuilder& After(const SystemId other) {
      registry_->AddOrderEdge(other, id_);
      return *this;
    }

    template <typename T>
    OrderBuilder& Before(const SystemHandle<T>& other) {
      registry_->AddOrderEdge(id_, other.Id());
      return *this;
    }

    OrderBuilder& Before(const SystemId other) {
      registry_->AddOrderEdge(id_, other);
      return *this;
    }

   private:
    Registry* registry_;
    SystemId id_;
  };

  void SetPhase(SystemId id, SystemPhase phase);

  template <typename T>
  void SetPhase(const SystemHandle<T>& handle, const SystemPhase phase) {
    SetPhase(handle.Id(), phase);
  }

  [[nodiscard]] SystemPhase GetPhase(SystemId id) const;

  template <typename T>
  OrderBuilder Order(const SystemHandle<T>& handle) {
    return {this, handle.Id()};
  }

  OrderBuilder Order(const SystemId id) { return {this, id}; }

  // Stores singleton service wrapped in shared_ptr to support move-only types.
  template <typename T>
  T& Set(T value) {
    const uint32_t family = GetComponentFamily<T>();
    auto ptr = std::make_shared<T>(std::move(value));
    T& ref = *ptr;
    if (family >= singleton_components_.size()) {
      singleton_components_.resize(family + 1);
    }
    singleton_components_[family] = std::move(ptr);
    return ref;
  }

  template <typename T>
  [[nodiscard]] const T& Get() const {
    const uint32_t family = GetComponentFamily<T>();
    if (family >= singleton_components_.size()) {
      throw std::runtime_error("Attempted to Get a singleton component that has not been Set.");
    }
    const auto& anyVal = singleton_components_[family];
    if (!anyVal.has_value()) {
      throw std::runtime_error("Attempted to Get a singleton component that has not been Set.");
    }
    try {
      const auto& ptr = std::any_cast<const std::shared_ptr<T>&>(anyVal);
      return *ptr;
    } catch (const std::bad_any_cast&) {
      throw std::runtime_error("Type mismatch in Get. This indicates a logic error.");
    }
  }

  template <typename T>
  T& Get() {
    return const_cast<T&>(static_cast<const std::decay_t<decltype(*this)>&>(*this).Get<T>());
  }

  // Returns nullptr if T has never been Set.
  template <typename T>
  [[nodiscard]] T* TryGet() noexcept {
    const uint32_t family = GetComponentFamily<T>();
    if (family >= singleton_components_.size()) return nullptr;
    const auto& anyVal = singleton_components_[family];
    if (!anyVal.has_value()) return nullptr;
    if (const auto* ptr = std::any_cast<std::shared_ptr<T>>(&anyVal)) return ptr->get();
    return nullptr;
  }

  template <typename T>
  [[nodiscard]] const T* TryGet() const noexcept {
    const uint32_t family = GetComponentFamily<T>();
    if (family >= singleton_components_.size()) return nullptr;
    const auto& anyVal = singleton_components_[family];
    if (!anyVal.has_value()) return nullptr;
    if (const auto* ptr = std::any_cast<std::shared_ptr<T>>(&anyVal)) return ptr->get();
    return nullptr;
  }

  // Resolves or creates a named zero-size tag component.
  Entity TagId(const std::string& name) {
    if (const auto it = tag_to_entity_.find(name); it != tag_to_entity_.end()) {
      return it->second;
    }
    const Entity tagEntity = CreateInternalEntity();
    component_registry_->RegisterTag(tagEntity.GetId(), name);
    tag_to_entity_.emplace(name, tagEntity);
    return tagEntity;
  }

  // Resolves or creates a compile-time typed tag component.
  template <typename T>
  Entity Tag() {
    static_assert(std::is_empty_v<T>, "Tag<T>() requires an empty struct type");
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      return family_to_entity_[family];
    }
    const auto entity = CreateInternalEntity();
    if (family >= family_to_entity_.size()) {
      family_to_entity_.resize(family + 1, Entity(static_cast<EcsId>(-1)));
    }
    family_to_entity_[family] = entity;
    component_registry_->RegisterTag(entity.GetId(), typeid(T).name());
    return entity;
  }

  void AddTag(const Entity entity, const Entity tagEntity) { TransitionAddComponent(entity, tagEntity.GetId()); }

  void AddTag(const Entity entity, const std::string& name) { AddTag(entity, TagId(name)); }

  template <typename T>
  void AddTag(const Entity entity) {
    TransitionAddComponent(entity, Tag<T>().GetId());
  }

  void RemoveTag(const Entity entity, const Entity tagEntity) { TransitionRemoveComponent(entity, tagEntity.GetId()); }

  void RemoveTag(const Entity entity, const std::string& name) {
    const auto it = tag_to_entity_.find(name);
    if (it == tag_to_entity_.end()) return;
    RemoveTag(entity, it->second);
  }

  template <typename T>
  void RemoveTag(const Entity entity) {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      TransitionRemoveComponent(entity, family_to_entity_[family].GetId());
    }
  }

  [[nodiscard]] bool HasTag(const Entity entity, const Entity tagEntity) const {
    const std::uint32_t id = entity.GetId();
    if (id >= entity_locations_.size() || !entity_manager_->IsValid(entity) || !entity_locations_[id].archetype) {
      return false;
    }
    return entity_locations_[id].archetype->HasComponent(tagEntity.GetId());
  }

  [[nodiscard]] bool HasTag(const Entity entity, const std::string& name) const {
    const auto tagIt = tag_to_entity_.find(name);
    if (tagIt == tag_to_entity_.end()) return false;
    return HasTag(entity, tagIt->second);
  }

  template <typename T>
  [[nodiscard]] bool HasTag(const Entity entity) const {
    const uint32_t family = GetComponentFamily<T>();
    if (family < family_to_entity_.size() && family_to_entity_[family].GetId() != static_cast<std::uint32_t>(-1) &&
        entity_manager_->IsValid(family_to_entity_[family])) {
      return HasTag(entity, family_to_entity_[family]);
    }
    return false;
  }

  // Relationships
  void AddPair(Entity entity, Entity relationship, Entity target);
  void RemovePair(Entity entity, Entity relationship, Entity target);

  bool HasPair(Entity entity, Entity relationship, Entity target);

  // Hierarchy helpers — modeled as a Pair with the ChildOf relationship.
  struct ChildOfRelation {};

  Entity ChildOfEntity() { return Component<ChildOfRelation>(); }

  void SetParent(Entity child, Entity parent);

  void ReorderChildren(Entity parent, std::span<const Entity> orderedChildren);

  [[nodiscard]] std::optional<Entity> GetParent(Entity child) const;

  [[nodiscard]] std::vector<Entity> GetChildren(Entity parent) const;

  // Allocation-free traversal of a parent's children - the per-frame alternative to
  // GetChildren's vector-by-value. func receives each child as Entity.
  template <typename F>
  void ForEachChild(const Entity parent, F&& func) const {
    auto&& callback = std::forward<F>(func);
    const auto it = parent_to_children_.find(parent.id);
    if (it == parent_to_children_.end()) return;
    for (const EntityID id : it->second) {
      callback(Entity{id});
    }
  }

  // Visit every hierarchy root: an entity that has children but no parent of its own.
  // O(number of parents), independent of total entity count - lets TransformSystem seed its
  // descent without scanning the whole world for parentless entities.
  template <typename F>
  void ForEachHierarchyRoot(F&& func) const {
    auto&& callback = std::forward<F>(func);
    for (const auto& parentId : parent_to_children_ | std::views::keys) {
      if (!child_to_parent_.contains(parentId)) {
        callback(Entity{parentId});
      }
    }
  }

  [[nodiscard]] float DeltaTime() const { return delta_time_; }

  [[nodiscard]] bool HasAnyPairs() const { return !pairs_.empty(); }

  [[nodiscard]] bool HasAnyChildPairs() const { return !child_to_parent_.empty(); }

  // Incremented on hierarchy mutation to invalidate cached root sets.
  [[nodiscard]] uint64_t HierarchyGeneration() const { return hierarchy_generation_; }

  // Incremented when a new archetype is registered.
  [[nodiscard]] uint64_t ArchetypeGeneration() const { return archetype_generation_; }

  // Incremented on any structural ECS mutation that may relocate chunk slots or destroy entities.
  [[nodiscard]] uint64_t StructuralEpoch() const noexcept { return structural_epoch_; }

  // Incremented each time ClearUserEntities() runs (used by FrameLoop to detect scene swaps).
  [[nodiscard]] uint64_t ClearUserEntitiesGeneration() const noexcept { return clear_user_entities_generation_; }

  // Creation-ordered log of archetypes for incremental query matching.
  [[nodiscard]] const std::vector<Archetype*>& ArchetypeLog() const { return archetype_log_; }

  // True if archetype contains every component ID in type.
  [[nodiscard]] static bool MatchesType(const Archetype& archetype, const ArchetypeType& type);

 private:
  Entity CreateInternalEntity();
  [[nodiscard]] bool WouldCreateHierarchyCycle(Entity child, Entity parent) const;
  bool DetachFromParent(Entity entity);
  bool CollectCascadeSubtree(Entity root, std::vector<Entity>& outOrder);
  [[nodiscard]] bool IsValidPairEndpoint(Entity entity) const;
  void CleanupAuthoredPairs(Entity entity);
  void CleanupTargetedPairs(Entity entity);
  void CleanupRelationshipPairs(Entity entity);
  void BlamSingleEntity(Entity entity);

  EntityLocation TransitionAddComponent(Entity entity, ComponentID componentId, bool* outShouldPromote = nullptr);
  EntityLocation TransitionRemoveComponent(Entity entity, ComponentID componentId);
  void PromoteToActive(const EntityLocation& location);
  Archetype* GetOrCreateArchetype(std::vector<ComponentID> componentIDs, ComponentID newComponentId);
  Archetype* GetOrCreateArchetypeRemove(std::vector<ComponentID> componentIDs, ComponentID removeComponentId);
  Archetype* GetOrCreateArchetypeFromSet(std::vector<ComponentID> componentIDs);
  Archetype* GetOrCreateArchetypeFromSpan(std::span<const ComponentID> componentIDs);
  [[nodiscard]] Archetype* FindExactArchetype(std::span<const ComponentID> componentIDs) const;
  [[nodiscard]] Archetype* FindExactArchetype(const std::vector<ComponentID>& componentIDs) const;
  Archetype* RegisterNewArchetype(std::span<const ComponentID> componentIDs);
  Archetype* RegisterNewArchetype(const std::vector<ComponentID>& componentIDs);

  void AddOrderEdge(SystemId before, SystemId after);
  void RebuildExecutionOrder();
  void EnsureExecutionOrder();

  void UpdatePhase(const std::vector<SystemId>& order, float deltaTime, bool isSimulation);
  void UpdatePhaseTimed(const std::vector<SystemId>& order);
  void FlushPendingDestruction();
  void FlushDespawns(const std::vector<Entity>& despawns);

  template <size_t N, size_t... Is, typename... TComponents>
  static void PlaceBundle(Archetype* archetype, const EntityLocation& location,
                          const std::array<Entity, N>& componentEntities, std::index_sequence<Is...>,
                          TComponents&&... comps) {
    (archetype->AddComponent(location, componentEntities[Is], std::forward<TComponents>(comps)), ...);
  }

  std::unique_ptr<EntityManager> entity_manager_;
  std::unique_ptr<ComponentRegistry> component_registry_;
  std::vector<EntityLocation> entity_locations_;
  std::unordered_map<ArchetypeID, std::unique_ptr<Archetype>> archetypes_;
  std::unique_ptr<Archetype> root_archetype_;
  std::vector<RegisteredSystem> systems_;
  std::vector<std::pair<SystemId, SystemId>> system_order_edges_;
  std::vector<SystemId> system_execution_order_;
  std::vector<SystemId> simulation_execution_order_;
  std::vector<SystemId> presentation_execution_order_;
  bool system_order_dirty_ = false;
  bool is_paused_ = false;
  bool system_timing_enabled_ = false;
  std::uint32_t last_frame_sim_steps_{0};
  std::vector<std::uint64_t> system_timings_ns_;
  std::uint64_t flush_timing_ns_{0};
  std::vector<std::any> singleton_components_;
  std::vector<Entity> family_to_entity_;
  std::unordered_map<std::string, Entity> tag_to_entity_;
  std::unordered_map<ComponentID, ArchetypeList> component_index_;
  std::vector<Archetype*> archetype_log_;
  std::unordered_map<EntityID, std::unordered_set<EcsId>> pairs_;
  std::unordered_map<std::uint32_t, std::unordered_set<EntityID>> target_to_pair_authors_;
  std::unordered_map<std::uint32_t, std::unordered_set<EntityID>> rel_to_pair_authors_;
  std::unordered_map<EntityID, std::vector<EntityID>> parent_to_children_;
  std::unordered_map<EntityID, Entity> child_to_parent_;
  std::vector<Entity> pending_blams_;
  std::vector<EntityID> pending_blam_seen_;
  std::vector<Entity> pending_despawns_;
  std::vector<EntityID> pending_despawn_seen_;
  std::vector<Entity> flush_blams_scratch_;
  std::vector<Entity> flush_despawns_scratch_;
  float delta_time_{};
  uint64_t archetype_generation_{0};
  uint64_t hierarchy_generation_{0};
  uint64_t structural_epoch_{0};
  uint64_t clear_user_entities_generation_{0};
  std::uint64_t user_entity_count_{0};
  std::unordered_set<std::uint32_t> internal_entity_ids_;
};

template <typename T>
inline T& ContextFacade::Component() const {
  const auto componentEntity = registry_->template Component<T>();
  void* ptr = get_component_ptr_(ctx_data_, componentEntity.GetId());
  return *static_cast<T*>(ptr);
}

inline bool ContextFacade::IsPaused() const { return registry_ != nullptr && registry_->IsPaused(); }
