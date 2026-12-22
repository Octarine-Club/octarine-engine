#pragma once

#include <concepts>
#include <cstdint>
#include <functional>
#include <sol/sol.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "ECS/Entity.h"
#include "ECS/Registry.h"
#include "Lua/Bindings/LuaBinding.h"
#include "Lua/LuaSchemaRegistry.h"

namespace octarine::lua_borrow {

template <typename B>
concept AcceptsNonTableLua = requires {
  { B::kAcceptsNonTable } -> std::convertible_to<bool>;
} && B::kAcceptsNonTable;

template <typename B>
void ValidateFromLuaInput(const sol::object& data) {
  if constexpr (!AcceptsNonTableLua<B>) {
    if (!data.valid() || !data.is<sol::table>()) {
      throw std::runtime_error(std::string(B::kLuaKey) + ": expected table");
    }
  }
}

#ifndef OCTARINE_SHIPPED

constexpr const char* kBorrowEpochKey = "__octarine_borrow_epoch";
constexpr const char* kBorrowEntityKey = "__octarine_borrow_entity";
constexpr const char* kBorrowPtrKey = "__octarine_borrow_ptr";
constexpr const char* kBorrowRegKey = "__octarine_borrow_reg";
constexpr const char* kBorrowGuardedField = "__octarine_borrow_guarded";

inline void PushWeakRegistryTable(lua_State* L, const char* regKey) {
  lua_getfield(L, LUA_REGISTRYINDEX, regKey);
  if (lua_istable(L, -1)) return;
  lua_pop(L, 1);
  lua_newtable(L);
  lua_newtable(L);
  lua_pushliteral(L, "k");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  lua_pushvalue(L, -1);
  lua_setfield(L, LUA_REGISTRYINDEX, regKey);
}

template <typename T>
void ValidateBorrowedUserdata(lua_State* L) {
  PushWeakRegistryTable(L, kBorrowEpochKey);
  lua_pushvalue(L, 1);
  lua_rawget(L, -2);
  if (lua_isinteger(L, -1) == 0) {
    lua_pop(L, 2);
    return;
  }
  const auto savedEpoch = static_cast<std::uint64_t>(lua_tointeger(L, -1));
  lua_pop(L, 1);  // leave epoch table at -1

  PushWeakRegistryTable(L, kBorrowRegKey);
  lua_pushvalue(L, 1);
  lua_rawget(L, -2);
  const auto* reg = static_cast<const Registry*>(lua_touserdata(L, -1));
  lua_pop(L, 2);
  if (reg == nullptr) {
    lua_pop(L, 1);
    return;
  }

  const std::uint64_t curEpoch = reg->StructuralEpoch();
  if (savedEpoch == curEpoch) {
    lua_pop(L, 1);
    return;
  }

  PushWeakRegistryTable(L, kBorrowEntityKey);
  lua_pushvalue(L, 1);
  lua_rawget(L, -2);
  const bool hasEntity = (lua_isinteger(L, -1) != 0);
  const auto entityId = hasEntity ? static_cast<EntityID>(lua_tointeger(L, -1)) : kInvalidEntityID;
  lua_pop(L, 2);

  PushWeakRegistryTable(L, kBorrowPtrKey);
  lua_pushvalue(L, 1);
  lua_rawget(L, -2);
  const void* savedPtr = lua_touserdata(L, -1);
  lua_pop(L, 2);

  const T* curPtr = hasEntity ? reg->TryGetComponentPtr<T>(Entity{entityId}) : nullptr;
  if (curPtr != nullptr && static_cast<const void*>(curPtr) == savedPtr) {
    lua_pushvalue(L, 1);
    lua_pushinteger(L, static_cast<lua_Integer>(curEpoch));
    lua_rawset(L, -3);
    lua_pop(L, 1);
    return;
  }

  lua_pop(L, 1);
  const char* luaKey = lua_tostring(L, lua_upvalueindex(2));
  const char* keyText = luaKey != nullptr ? luaKey : "component";
  luaL_error(L,
             "Stale borrowed component '%s' on entity %I: component storage was relocated or entity was destroyed "
             "after borrow. Re-fetch via registry.try_get_%s(e).",
             keyText, static_cast<lua_Integer>(entityId), keyText);
}

template <typename T>
int BorrowIndexDispatch(lua_State* L) {
  ValidateBorrowedUserdata<T>(L);
  lua_pushvalue(L, lua_upvalueindex(1));
  if (lua_isfunction(L, -1)) {
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_call(L, 2, 1);
    return 1;
  }
  if (lua_istable(L, -1)) {
    lua_pushvalue(L, 2);
    lua_gettable(L, -2);
    return 1;
  }
  lua_pushnil(L);
  return 1;
}

template <typename T>
int BorrowNewIndexDispatch(lua_State* L) {
  ValidateBorrowedUserdata<T>(L);
  lua_pushvalue(L, lua_upvalueindex(1));
  if (lua_isfunction(L, -1)) {
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_pushvalue(L, 3);
    lua_call(L, 3, 0);
    return 0;
  }
  if (lua_istable(L, -1)) {
    lua_pushvalue(L, 2);
    lua_pushvalue(L, 3);
    lua_settable(L, -3);
    return 0;
  }
  return luaL_error(L, "attempt to assign to read-only component");
}

template <typename T>
void EnsureBorrowMetatableGuarded(lua_State* L, int udIdx, const char* luaKey) {
  if (lua_getmetatable(L, udIdx) == 0) return;
  lua_getfield(L, -1, kBorrowGuardedField);
  const bool alreadyGuarded = (lua_toboolean(L, -1) != 0);
  lua_pop(L, 1);
  if (alreadyGuarded) {
    lua_pop(L, 1);
    return;
  }

  lua_pushliteral(L, "__index");
  lua_rawget(L, -2);
  lua_pushstring(L, luaKey);
  lua_pushcclosure(L, &BorrowIndexDispatch<T>, 2);
  lua_setfield(L, -2, "__index");

  lua_pushliteral(L, "__newindex");
  lua_rawget(L, -2);
  lua_pushstring(L, luaKey);
  lua_pushcclosure(L, &BorrowNewIndexDispatch<T>, 2);
  lua_setfield(L, -2, "__newindex");

  lua_pushboolean(L, 1);
  lua_setfield(L, -2, kBorrowGuardedField);
  lua_pop(L, 1);
}

template <typename T>
sol::object WrapBorrowedPtr(sol::this_state s, const Registry* reg, const Entity entity, T* ptr, const char* luaKey) {
  if (reg == nullptr || ptr == nullptr) {
    return sol::lua_nil;
  }
  lua_State* L = s;
  sol::object obj = sol::make_object(s, ptr);
  obj.push(L);
  const int udIdx = lua_gettop(L);
  EnsureBorrowMetatableGuarded<T>(L, udIdx, luaKey);

  PushWeakRegistryTable(L, kBorrowEpochKey);
  lua_pushvalue(L, udIdx);
  lua_pushinteger(L, static_cast<lua_Integer>(reg->StructuralEpoch()));
  lua_rawset(L, -3);
  lua_pop(L, 1);

  PushWeakRegistryTable(L, kBorrowEntityKey);
  lua_pushvalue(L, udIdx);
  lua_pushinteger(L, static_cast<lua_Integer>(entity.id));
  lua_rawset(L, -3);
  lua_pop(L, 1);

  PushWeakRegistryTable(L, kBorrowPtrKey);
  lua_pushvalue(L, udIdx);
  lua_pushlightuserdata(L, static_cast<void*>(ptr));
  lua_rawset(L, -3);
  lua_pop(L, 1);

  PushWeakRegistryTable(L, kBorrowRegKey);
  lua_pushvalue(L, udIdx);
  lua_pushlightuserdata(L, const_cast<Registry*>(reg));
  lua_rawset(L, -3);
  lua_pop(L, 1);

  lua_pop(L, 1);  // pop pushed obj
  return obj;
}

#endif  // OCTARINE_SHIPPED

}  // namespace octarine::lua_borrow

class LuaComponentRegistry {
 public:
  struct Entry {
    using AttachFn = void (*)(Registry*, Entity, const sol::object&);
    using BindUsertypeFn = void (*)(sol::state&);
    using BindRegistryAccessorsFn = void (*)(sol::table&, Registry*);

    std::string luaKey;
    std::string usertypeName;
    AttachFn attach = nullptr;
    BindUsertypeFn bindUsertype = nullptr;
    BindRegistryAccessorsFn bindRegistryAccessors = nullptr;
  };

  // Registers a component's sol2 usertype and `registry.<op>_<key>` accessors.
  // Borrow invalidation note: `get_<key>` and `try_get_<key>` return zero-copy references (`T&` / `T*`)
  // into SoA archetype chunks. Structural ECS mutations on the entity or same chunk (`add_<key>`,
  // `remove_<key>`, `create_entity`, `blam_entity`, `add_tag`, `remove_tag`) may relocate chunk
  // storage and invalidate previously obtained component references; re-fetch after structural changes.
  // Non-shipped builds guard borrowed component usertypes against stale/relocated dereferences.
  template <typename T>
  static void registerComponent() {
    using B = LuaBinding<T>;
    using octarine::lua_schema::LuaSchemaRegistry;
    LuaSchemaRegistry::QueueUsertypeIntrospection<T>(B::kUsertypeName);
    Entry entry;
    entry.luaKey = B::kLuaKey;
    entry.usertypeName = B::kUsertypeName;
    entry.attach = [](Registry* r, Entity e, const sol::object& d) {
      octarine::lua_borrow::ValidateFromLuaInput<B>(d);
      r->AddComponent(e, B::fromLua(d));
    };
    entry.bindUsertype = [](sol::state& lua) { B::bindUsertype(lua); };
    entry.bindRegistryAccessors = [](sol::table& reg, Registry* r) {
      const std::string key(B::kLuaKey);
      const std::string utName(B::kUsertypeName);
      const std::string optUtName = utName + "?";
      LuaSchemaRegistry::SetFunction(reg, "registry", "has_" + key,
                                     [r](const Entity e) -> bool { return r != nullptr && r->HasComponent<T>(e); });
#ifndef OCTARINE_SHIPPED
      LuaSchemaRegistry::SetFunction(
          reg, "registry", "get_" + key,
          [r](const Entity e, const sol::this_state s) -> sol::object {
            T& comp = r->GetComponent<T>(e);
            return octarine::lua_borrow::WrapBorrowedPtr<T>(s, r, e, &comp, B::kLuaKey);
          },
          {}, utName);
      LuaSchemaRegistry::SetFunction(
          reg, "registry", "try_get_" + key,
          [r](const sol::optional<Entity> e, const sol::this_state s) -> sol::object {
            if (r == nullptr || !e.has_value()) return sol::lua_nil;
            return octarine::lua_borrow::WrapBorrowedPtr<T>(s, r, *e, r->TryGetComponentPtr<T>(*e), B::kLuaKey);
          },
          {}, optUtName);
      LuaSchemaRegistry::SetFunction(
          reg, "registry", "add_" + key,
          [r](const Entity e, const sol::optional<sol::object>& data, const sol::this_state s) -> sol::object {
            if (r == nullptr || !r->IsAlive(e)) {
              return sol::lua_nil;
            }
            sol::state_view luaView(s);
            const sol::object effData = (data.has_value() && data->valid() && *data != sol::lua_nil)
                                            ? *data
                                            : sol::make_object(luaView, luaView.create_table());
            octarine::lua_borrow::ValidateFromLuaInput<B>(effData);
            r->AddComponent(e, B::fromLua(effData));
            return octarine::lua_borrow::WrapBorrowedPtr<T>(s, r, e, r->TryGetComponentPtr<T>(e), B::kLuaKey);
          },
          {}, optUtName);
#else
      LuaSchemaRegistry::SetFunction(reg, "registry", "get_" + key,
                                     [r](const Entity e) -> T& { return r->GetComponent<T>(e); });
      LuaSchemaRegistry::SetFunction(reg, "registry", "try_get_" + key, [r](const sol::optional<Entity> e) -> T* {
        if (r == nullptr || !e.has_value()) {
          return nullptr;
        }
        return r->TryGetComponentPtr<T>(*e);
      });
      LuaSchemaRegistry::SetFunction(
          reg, "registry", "add_" + key,
          [r](const Entity e, const sol::optional<sol::object>& data, const sol::this_state s) -> T* {
            if (r == nullptr || !r->IsAlive(e)) {
              return nullptr;
            }
            sol::state_view luaView(s);
            const sol::object effData = (data.has_value() && data->valid() && *data != sol::lua_nil)
                                            ? *data
                                            : sol::make_object(luaView, luaView.create_table());
            octarine::lua_borrow::ValidateFromLuaInput<B>(effData);
            r->AddComponent(e, B::fromLua(effData));
            return r->TryGetComponentPtr<T>(e);
          });
#endif
      LuaSchemaRegistry::SetFunction(reg, "registry", "remove_" + key, [r](const sol::optional<Entity> e) -> bool {
        if (r == nullptr || !e.has_value() || !r->HasComponent<T>(*e)) {
          return false;
        }
        r->RemoveComponent<T>(*e);
        return true;
      });
    };
    entries().push_back(std::move(entry));
  }

  static const std::vector<Entry>& all() { return entries(); }

  static const Entry* find(const std::string& luaKey) {
    for (const auto& entry : entries()) {
      if (entry.luaKey == luaKey) return &entry;
    }
    return nullptr;
  }

  static void clear() { entries().clear(); }

 private:
  static std::vector<Entry>& entries() {
    static std::vector<Entry> instance;
    return instance;
  }
};
