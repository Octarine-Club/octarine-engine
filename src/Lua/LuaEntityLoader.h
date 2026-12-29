#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/CapsuleColliderComponent.h"
#include "Components/CapsulePrimitiveComponent.h"
#include "Components/CircleColliderComponent.h"
#include "Components/CirclePrimitiveComponent.h"
#include "Components/ColorGridComponent.h"
#include "Components/EntityMaskComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/LineColliderComponent.h"
#include "Components/LinePrimitiveComponent.h"
#include "Components/NameComponent.h"
#include "Components/PivotComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RotationComponent.h"
#include "Components/ScaleComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/TriangleColliderComponent.h"
#include "Components/TrianglePrimitiveComponent.h"
#include "Components/UIButtonComponent.h"
#include "ECS/Registry.h"
#include "General/AngleUnit.h"
#include "General/Logger.h"
#include "Lua/Bindings/LuaBinding.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/LuaSafeNumbers.h"

class LuaEntityLoader {
 public:
  static constexpr std::size_t kMaxEntityDepth = 64;
  static constexpr std::size_t kMaxEntitiesPerLoad = 16384;

  // Reads `tag`/`tags`/`group`/`groups` (string or list of strings) and applies each as a label
  // tag on the entity. `group(s)` is a back-compat alias for `tag(s)`.
  static void TagAndGroupEntity(const sol::table& currentData, Registry* registry, const Entity& entity) {
    ApplyTagField(currentData, "tag", registry, entity);
    ApplyTagField(currentData, "tags", registry, entity);
  }

  // Reads top-level `name` string and attaches a NameComponent. Accepts plain strings only at
  // the top level (`components.name = "foo"` also works via the registry lookup below).
  static void ApplyName(const sol::table& currentData, Registry* registry, const Entity& entity) {
    const sol::object value = currentData.get<sol::object>("name");
    if (value.is<std::string>()) {
      const std::string n = value.as<std::string>();
      if (!n.empty()) registry->AddComponent(entity, NameComponent(n));
    }
  }

  struct ComponentMaskAndCollider {
    std::optional<int> mask;
    bool hasCollider = false;
  };

  [[nodiscard]] static bool HasAnyColliderTable(const sol::table& t) {
    constexpr const char* kColliderKeys[] = {"box_collider", "circle_collider", "capsule_collider", "triangle_collider",
                                             "line_collider"};
    return std::ranges::any_of(kColliderKeys, [&t](const char* key) {
      const sol::object obj = t.get<sol::object>(key);
      return obj.valid() && obj.is<sol::table>();
    });
  }

  static void ScanInnerComponentTable(const sol::table& inner, ComponentMaskAndCollider& result) {
    if (!result.mask.has_value()) {
      result.mask = octarine::lua_safe::ReadOptIntegral<int>(inner, "entity_mask");
    }
    if (!result.hasCollider && HasAnyColliderTable(inner)) {
      result.hasCollider = true;
    }
  }

  static ComponentMaskAndCollider ScanComponentsForMaskAndCollider(const sol::table& currentData) {
    ComponentMaskAndCollider result;
    const sol::object componentsObj = currentData.get<sol::object>("components");
    if (!componentsObj.valid() || !componentsObj.is<sol::table>()) {
      return result;
    }

    const sol::table components = componentsObj.as<sol::table>();
    result.mask = octarine::lua_safe::ReadOptIntegral<int>(components, "entity_mask");
    result.hasCollider = HasAnyColliderTable(components);

    if (result.hasCollider && result.mask.has_value()) {
      return result;
    }

    for (const auto& [name, data] : components) {
      if (data.is<sol::table>() && (name.is<int>() || name.is<size_t>())) {
        ScanInnerComponentTable(data.as<sol::table>(), result);
        if (result.hasCollider && result.mask.has_value()) {
          break;
        }
      }
    }
    return result;
  }

  // Reads top-level `mask` int from the entity table and attaches an EntityMaskComponent.
  // Also attaches a default EntityMaskComponent when the entity declares a `box_collider`
  // (KDTreeCollisionSystem queries this component, so collider entities must have one).
  static void ApplyEntityMask(const sol::table& currentData, Registry* registry, const Entity& entity) {
    const auto topLevelMask = octarine::lua_safe::ReadOptIntegral<int>(currentData, "entity_mask");
    const auto [componentMask, hasCollider] = ScanComponentsForMaskAndCollider(currentData);

    if (topLevelMask.has_value() && componentMask.has_value()) {
      Logger::Error("LoadEntityFromLua: entity_mask set at both top-level and components - pick one. Skipping mask.");
      return;
    }

    if (!topLevelMask.has_value() && !componentMask.has_value() && !hasCollider) return;

    const int raw = topLevelMask.value_or(componentMask.value_or(Constants::kDefaultEntityMask));
    registry->AddComponent(entity, EntityMaskComponent(EntityMask(static_cast<unsigned long long>(raw))));
  }

  static void ProcessTransformEntry(Registry* registry, const Entity& entity, const sol::object& data) {
    if (!data.is<sol::table>()) {
      Logger::Error("LoadEntityFromLua: 'transform' must be a table.");
      return;
    }
    const sol::table t = data.as<sol::table>();
    using namespace LuaComponentHelpers;
    if (t.get<sol::object>("position").valid()) {
      registry->AddComponent(entity, PositionComponent(SafeGetVec2(t, "position")));
    }
    if (t.get<sol::object>("scale").valid()) {
      if (const sol::object scaleObj = t.get<sol::object>("scale"); scaleObj.is<float>()) {
        const auto uniform = scaleObj.as<float>();
        registry->AddComponent(entity, ScaleComponent(uniform, uniform));
      } else {
        registry->AddComponent(entity, ScaleComponent(SafeGetVec2(t, "scale", 1.0f, 1.0f)));
      }
    }
    if (t.get<sol::object>("rotation").valid()) {
      registry->AddComponent(
          entity, RotationComponent(octarine::AngleUnits::ToRadians(SafeGetOptionalValue<float>(t, "rotation", 0.0F))));
    }
    if (t.get<sol::object>("pivot").valid()) {
      registry->AddComponent(
          entity, PivotComponent(SafeGetVec2(t, "pivot", PivotComponent::kDefaultX, PivotComponent::kDefaultY)));
    }
  }

  static void ProcessComponentEntry(Registry* registry, const Entity& entity, const std::string& componentName,
                                    const sol::object& data) {
    if (componentName == "entity_mask") return;

    if (componentName == "transform") {
      ProcessTransformEntry(registry, entity, data);
      return;
    }

    if (const auto* entry = LuaComponentRegistry::find(componentName)) {
      entry->attach(registry, entity, data);
    } else {
      Logger::Error("LoadEntityFromLua: Unknown component type '" + componentName + "' in Lua table.");
    }
  }

  static void LoadEntityComponents(const sol::table& currentData, Registry* registry, const Entity& entity) {
    const sol::object componentsObj = currentData.get<sol::object>("components");
    if (!componentsObj.valid() || !componentsObj.is<sol::table>()) {
      Logger::Info("LoadEntityFromLua: Entity has no 'components' table. Skipping.");
      return;
    }

    const sol::table componentsTable = componentsObj.as<sol::table>();
    for (const auto& [name, data] : componentsTable) {
      if (data.is<sol::table>() && (name.is<int>() || name.is<size_t>())) {
        for (const auto& [innerName, innerData] : data.as<sol::table>()) {
          if (innerName.is<std::string>()) {
            ProcessComponentEntry(registry, entity, innerName.as<std::string>(), innerData);
          }
        }
      } else if (name.is<std::string>()) {
        ProcessComponentEntry(registry, entity, name.as<std::string>(), data);
      }
    }

    MaybeAttachGlobalTransform(registry, entity);
  }

  /**
   * @brief Loads entities from a Lua table definition, creating them in the registry->
   *
   * This function iteratively processes a tree-like structure of entities from a Lua
   * table. It uses a stack to manage parent-child relationships and avoid deep recursion.
   *
   * @param registry A pointer to the game's entity-component-system registry->
   * @param entityData The top-level sol::table containing the entity definition.
   * @return The root entity created from the table, or std::nullopt when the table is invalid.
   */
  static std::optional<Entity> LoadEntityFromLua(Registry* registry, const sol::table& entityData) {
    if (registry == nullptr || !entityData.valid()) {
      Logger::Error("LoadEntityFromLua: Invalid root entity data table.");
      return std::nullopt;
    }

    const Entity rootEntity = registry->CreateEntity();
    PopulateEntity(entityData, registry, rootEntity);

    // Fast path for flat 1-entity tables: avoid allocating traversal state when no child
    // `entities` table is present.
    const sol::object childEntitiesObj = entityData.get<sol::object>("entities");
    if (!childEntitiesObj.valid() || !childEntitiesObj.is<sol::table>()) {
      return rootEntity;
    }

    LoadChildSubtree(registry, rootEntity, entityData.pointer(), childEntitiesObj.as<sol::table>());
    return rootEntity;
  }

 private:
  struct LoadFrame {
    sol::table data;
    Entity parent{kInvalidEntityID};
    const void* tablePtr = nullptr;
    std::size_t depth = 0;
    bool isExit = false;
  };

  struct AncestorPath {
    std::array<const void*, kMaxEntityDepth + 1> ptrs{};
    std::size_t count = 0;

    [[nodiscard]] bool Contains(const void* ptr) const {
      if (ptr == nullptr) return false;
      return std::any_of(ptrs.begin(), ptrs.begin() + static_cast<std::ptrdiff_t>(count),
                         [ptr](const void* ancestor) { return ancestor == ptr; });
    }

    void Push(const void* ptr) {
      if (ptr != nullptr && count < ptrs.size()) {
        ptrs[count++] = ptr;
      }
    }

    void Pop(const void* ptr) {
      if (ptr != nullptr && count > 0) {
        --count;
      }
    }
  };

  static void PopulateEntity(const sol::table& entityData, Registry* registry, const Entity& entity) {
    ApplyName(entityData, registry, entity);
    TagAndGroupEntity(entityData, registry, entity);
    ApplyEntityMask(entityData, registry, entity);
    LoadEntityComponents(entityData, registry, entity);
  }

  static void PushChildFrames(const sol::table& childEntitiesTable, const Entity& parentEntity,
                              const std::size_t childDepth, std::vector<LoadFrame>& frames) {
    const std::size_t insertStart = frames.size();
    for (const auto& [key, value] : childEntitiesTable) {
      (void)key;
      if (!value.is<sol::table>()) {
        Logger::Error("LoadEntityFromLua: 'entities' entry is not a table; skipping.");
        continue;
      }
      if (frames.capacity() == 0) {
        const std::size_t hint = std::max<std::size_t>(std::min<std::size_t>(childEntitiesTable.size(), 252) + 4, 16);
        frames.reserve(hint);
      }
      sol::table childTable = value.as<sol::table>();
      const void* childPtr = childTable.pointer();
      frames.push_back(LoadFrame{std::move(childTable), parentEntity, childPtr, childDepth, false});
    }
    std::reverse(frames.begin() + static_cast<std::ptrdiff_t>(insertStart), frames.end());
  }

  [[nodiscard]] static bool TryEnterFrame(const LoadFrame& frame, AncestorPath& activePath) {
    if (frame.depth > kMaxEntityDepth) {
      Logger::Error("LoadEntityFromLua: entity nesting exceeds maximum depth; skipping subtree.");
      return false;
    }
    if (activePath.Contains(frame.tablePtr)) {
      Logger::Error("LoadEntityFromLua: cyclic entity table detected; skipping cycle.");
      return false;
    }
    activePath.Push(frame.tablePtr);
    return true;
  }

  static void LoadChildSubtree(Registry* registry, const Entity& rootEntity, const void* rootTablePtr,
                               const sol::table& rootChildren) {
    AncestorPath activePath;
    activePath.Push(rootTablePtr);

    std::vector<LoadFrame> frames;
    PushChildFrames(rootChildren, rootEntity, 1, frames);

    std::size_t createdCount = 1;
    while (!frames.empty()) {
      LoadFrame frame = std::move(frames.back());
      frames.pop_back();

      if (frame.isExit) {
        activePath.Pop(frame.tablePtr);
        continue;
      }
      if (createdCount >= kMaxEntitiesPerLoad) {
        Logger::Error("LoadEntityFromLua: entity count exceeds per-load limit; stopping traversal.");
        break;
      }
      if (!TryEnterFrame(frame, activePath)) {
        continue;
      }

      // Push exit marker before children so activePath tracks only the current ancestor chain,
      // allowing shared non-cyclic sibling prefab tables while rejecting cycles.
      frames.push_back(LoadFrame{sol::lua_nil, Entity(kInvalidEntityID), frame.tablePtr, frame.depth, true});

      const Entity entity = registry->CreateEntity();
      ++createdCount;
      registry->SetParent(entity, frame.parent);
      PopulateEntity(frame.data, registry, entity);

      const sol::object childEntitiesObj = frame.data.get<sol::object>("entities");
      if (childEntitiesObj.valid() && childEntitiesObj.is<sol::table>()) {
        const sol::table childTable = childEntitiesObj.as<sol::table>();
        if (frame.depth >= kMaxEntityDepth) {
          if (!childTable.empty()) {
            Logger::Error("LoadEntityFromLua: entity nesting exceeds maximum depth; skipping subtree.");
          }
        } else {
          PushChildFrames(childTable, entity, frame.depth + 1, frames);
        }
      }
    }
  }
  // Add a GlobalTransformComponent iff (a) any local transform component is present and
  // (b) at least one world-space consumer system (sprite/primitive/collider/UI button/text label)
  // is attached. Keeps script-only or camera-anchor entities lean.
  static void MaybeAttachGlobalTransform(Registry* registry, const Entity& entity) {
    const bool isGrid = registry->HasComponent<ColorGridComponent>(entity);
    if (isGrid && !registry->HasComponent<PositionComponent>(entity)) {
      registry->AddComponent(entity, PositionComponent{});
    }

    const bool hasAnyLocal = registry->HasComponent<PositionComponent>(entity) ||
                             registry->HasComponent<ScaleComponent>(entity) ||
                             registry->HasComponent<RotationComponent>(entity);
    if (!hasAnyLocal) return;

    const bool needsGlobal =
        registry->HasComponent<SpriteComponent>(entity) || registry->HasComponent<SquarePrimitiveComponent>(entity) ||
        registry->HasComponent<CirclePrimitiveComponent>(entity) ||
        registry->HasComponent<LinePrimitiveComponent>(entity) ||
        registry->HasComponent<TrianglePrimitiveComponent>(entity) ||
        registry->HasComponent<CapsulePrimitiveComponent>(entity) ||
        registry->HasComponent<ColorGridComponent>(entity) || registry->HasComponent<BoxColliderComponent>(entity) ||
        registry->HasComponent<CircleColliderComponent>(entity) ||
        registry->HasComponent<CapsuleColliderComponent>(entity) ||
        registry->HasComponent<TriangleColliderComponent>(entity) ||
        registry->HasComponent<LineColliderComponent>(entity) || registry->HasComponent<UIButtonComponent>(entity) ||
        registry->HasComponent<TextLabelComponent>(entity);
    if (!needsGlobal) return;

    if (registry->HasComponent<GlobalTransformComponent>(entity)) return;
    GlobalTransformComponent global{};
    if (registry->HasComponent<PositionComponent>(entity)) {
      global.position = registry->GetComponent<PositionComponent>(entity).value;
    }
    if (registry->HasComponent<ScaleComponent>(entity)) {
      global.scale = registry->GetComponent<ScaleComponent>(entity).value;
    }
    if (registry->HasComponent<RotationComponent>(entity)) {
      global.rotation = registry->GetComponent<RotationComponent>(entity).value;
    }
    if (registry->HasComponent<PivotComponent>(entity) || registry->HasComponent<SpriteComponent>(entity) ||
        registry->HasComponent<SquarePrimitiveComponent>(entity) ||
        registry->HasComponent<BoxColliderComponent>(entity)) {
      const glm::vec2 normPivot = registry->HasComponent<PivotComponent>(entity)
                                      ? registry->GetComponent<PivotComponent>(entity).value
                                      : glm::vec2(PivotComponent::kDefaultX, PivotComponent::kDefaultY);
      glm::vec2 localSize{0.0F, 0.0F};
      if (registry->HasComponent<SpriteComponent>(entity)) {
        const auto& s = registry->GetComponent<SpriteComponent>(entity);
        localSize = {s.width, s.height};
      } else if (registry->HasComponent<SquarePrimitiveComponent>(entity)) {
        const auto& sq = registry->GetComponent<SquarePrimitiveComponent>(entity);
        localSize = {sq.width, sq.height};
      } else if (registry->HasComponent<BoxColliderComponent>(entity)) {
        const auto& c = registry->GetComponent<BoxColliderComponent>(entity);
        localSize = {static_cast<float>(c.width), static_cast<float>(c.height)};
      }
      const glm::vec2 anchor = localSize * normPivot;
      global.position += anchor * (glm::vec2(1.0F, 1.0F) - global.scale);
      global.pivot = anchor * global.scale;
    }
    registry->AddComponent(entity, global);
  }

  static void ApplyTagField(const sol::table& currentData, const char* key, Registry* registry, const Entity& entity) {
    const sol::object value = currentData.get<sol::object>(key);
    if (!value.valid()) return;

    if (value.is<std::string>()) {
      const std::string name = value.as<std::string>();
      if (!name.empty()) registry->AddTag(entity, name);
      return;
    }

    if (value.is<sol::table>()) {
      for (const auto& [_, inner] : value.as<sol::table>()) {
        if (!inner.is<std::string>()) continue;
        const std::string name = inner.as<std::string>();
        if (!name.empty()) registry->AddTag(entity, name);
      }
    }
  }
};
