#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <sol/sol.hpp>
#include <stdexcept>
#include <string>
#include <type_traits>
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

template <typename T>
inline const char kBorrowTypeTag = 0;

template <typename T>
inline const char kBorrowMetatableKey = 0;

// Inline borrow-guard header stored directly inside the Lua userdata payload.
// `ptr` sits at offset 0 so sol2's standard pointer-usertype getter reads `T*`
// seamlessly while validation reads `reg`, `entity`, `epoch`, and `typeTag`
// directly from the userdata without weak-key ephemeron tables or string lookups.
template <typename T>
struct BorrowedComponentGuard {
  T* ptr = nullptr;
  const Registry* reg = nullptr;
  EntityID entity = kInvalidEntityID;
  std::uint64_t epoch = 0;
  const void* typeTag = nullptr;
};

template <typename T>
[[nodiscard]] BorrowedComponentGuard<T>* TryGetBorrowedGuard(lua_State* L, const int idx) noexcept {
  if (lua_type(L, idx) != LUA_TUSERDATA) {
    return nullptr;
  }
  const std::size_t rawLen = lua_rawlen(L, idx);
  if (rawLen < sizeof(BorrowedComponentGuard<T>)) {
    return nullptr;
  }
  void* raw = lua_touserdata(L, idx);
  if (raw == nullptr) {
    return nullptr;
  }
  void* aligned = sol::detail::align_usertype_pointer(raw);
  const auto offset = static_cast<std::size_t>(static_cast<char*>(aligned) - static_cast<char*>(raw));
  if (offset + sizeof(BorrowedComponentGuard<T>) > rawLen) {
    return nullptr;
  }
  if ((reinterpret_cast<std::uintptr_t>(aligned) % alignof(BorrowedComponentGuard<T>)) != 0U) {
    return nullptr;
  }
  std::uintptr_t tag = 0U;
  static_assert(sizeof(tag) == sizeof(BorrowedComponentGuard<T>::typeTag));
  std::memcpy(&tag, static_cast<const char*>(aligned) + offsetof(BorrowedComponentGuard<T>, typeTag), sizeof(tag));
  if (tag != std::bit_cast<std::uintptr_t>(static_cast<const void*>(&kBorrowTypeTag<T>))) {
    return nullptr;
  }
  return static_cast<BorrowedComponentGuard<T>*>(aligned);
}

template <typename T>
void ValidateBorrowedUserdata(lua_State* L) {
  auto* guard = TryGetBorrowedGuard<T>(L, 1);
  if (guard == nullptr || guard->reg == nullptr) {
    return;
  }

  const Registry* reg = guard->reg;
  const std::uint64_t curEpoch = reg->StructuralEpoch();
  if (guard->epoch == curEpoch) {
    return;
  }

  const T* curPtr = (guard->entity != kInvalidEntityID) ? reg->TryGetComponentPtr<T>(Entity{guard->entity}) : nullptr;
  if (curPtr != nullptr && curPtr == guard->ptr) {
    guard->epoch = curEpoch;
    return;
  }

  const char* luaKey = lua_tostring(L, lua_upvalueindex(2));
  const char* keyText = luaKey != nullptr ? luaKey : "component";
  luaL_error(L,
             "Stale borrowed component '%s' on entity %I: component storage was relocated or entity was destroyed "
             "after borrow. Re-fetch via registry.try_get_%s(e).",
             keyText, static_cast<lua_Integer>(guard->entity), keyText);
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
void EnsureBorrowMetatableGuarded(lua_State* L, const char* luaKey) {
  // Expects the target metatable at stack top (-1) and preserves stack top (-1).
  // Inspect actual metamethods rather than a sticky flag so sol::new_usertype<T>
  // re-registration (which overwrites __index/__newindex in place) self-heals.
  lua_pushliteral(L, "__index");
  lua_rawget(L, -2);
  if (lua_tocfunction(L, -1) != &BorrowIndexDispatch<T>) {
    lua_pushstring(L, luaKey);
    lua_pushcclosure(L, &BorrowIndexDispatch<T>, 2);
    lua_setfield(L, -2, "__index");
  } else {
    lua_pop(L, 1);
  }

  lua_pushliteral(L, "__newindex");
  lua_rawget(L, -2);
  if (lua_tocfunction(L, -1) != &BorrowNewIndexDispatch<T>) {
    lua_pushstring(L, luaKey);
    lua_pushcclosure(L, &BorrowNewIndexDispatch<T>, 2);
    lua_setfield(L, -2, "__newindex");
  } else {
    lua_pop(L, 1);
  }
}

template <typename T>
void InvalidateCachedMetatable(lua_State* L, const char* luaKey) {
  if (L == nullptr) {
    return;
  }
  lua_pushnil(L);
  lua_rawsetp(L, LUA_REGISTRYINDEX, &kBorrowMetatableKey<T>);
  const char* metaKey = &sol::usertype_traits<T*>::metatable()[0];
  if (luaL_getmetatable(L, metaKey) == LUA_TTABLE) {
    EnsureBorrowMetatableGuarded<T>(L, luaKey);
  }
  lua_pop(L, 1);
}

template <typename T>
int PushBorrowedUserdata(lua_State* L, const Registry* reg, const Entity entity, T* ptr, const char* luaKey) {
  static_assert(std::is_standard_layout_v<BorrowedComponentGuard<T>>,
                "BorrowedComponentGuard<T> must be standard-layout");
  static_assert(std::is_trivially_destructible_v<BorrowedComponentGuard<T>>,
                "BorrowedComponentGuard<T> must be trivially destructible");
  static_assert(offsetof(BorrowedComponentGuard<T>, ptr) == 0,
                "BorrowedComponentGuard<T>::ptr must sit at offset 0 for sol2 compatibility");
  static_assert(alignof(BorrowedComponentGuard<T>) <= alignof(void*),
                "BorrowedComponentGuard<T> alignment must fit sol2 userdata pointer alignment");

  if (reg == nullptr || ptr == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  luaL_checkstack(L, 4, "not enough Lua stack space for borrowed component");

  constexpr std::size_t kAllocSize = sol::detail::aligned_space_for<BorrowedComponentGuard<T>>();
  void* raw = sol::detail::alloc_newuserdata(L, kAllocSize);
  void* aligned = sol::detail::align_usertype_pointer(raw);
  if ((reinterpret_cast<std::uintptr_t>(aligned) % alignof(BorrowedComponentGuard<T>)) != 0U) {
    lua_pop(L, 1);
    return sol::stack::push(L, ptr);
  }
  auto* guard = std::construct_at(static_cast<BorrowedComponentGuard<T>*>(aligned));
  guard->ptr = ptr;
  guard->reg = reg;
  guard->entity = entity.id;
  guard->epoch = reg->StructuralEpoch();
  guard->typeTag = static_cast<const void*>(&kBorrowTypeTag<T>);

  if (lua_rawgetp(L, LUA_REGISTRYINDEX, &kBorrowMetatableKey<T>) != LUA_TTABLE) {
    lua_pop(L, 1);
    const char* metaKey = &sol::usertype_traits<T*>::metatable()[0];
    if (luaL_newmetatable(L, metaKey) == 1) {
      sol::stack::stack_detail::set_undefined_methods_on<T*>(sol::stack_reference(L, -1));
    }
    EnsureBorrowMetatableGuarded<T>(L, luaKey);
    lua_pushvalue(L, -1);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &kBorrowMetatableKey<T>);
  }
  lua_setmetatable(L, -2);
  return 1;
}

template <typename T>
struct BorrowedPtr {
  const Registry* reg = nullptr;
  Entity entity{kInvalidEntityID};
  T* ptr = nullptr;
  const char* luaKey = nullptr;
};

template <typename T>
int sol_lua_push(sol::types<BorrowedPtr<T>>, lua_State* L, const BorrowedPtr<T>& borrowed) {
  return PushBorrowedUserdata<T>(L, borrowed.reg, borrowed.entity, borrowed.ptr, borrowed.luaKey);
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
    entry.bindUsertype = [](sol::state& lua) {
      B::bindUsertype(lua);
#ifndef OCTARINE_SHIPPED
      octarine::lua_borrow::InvalidateCachedMetatable<T>(lua.lua_state(), B::kLuaKey);
#endif
    };
    entry.bindRegistryAccessors = &BindRegistryAccessors<T>;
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
  template <typename T>
  static T* AddComponentFromLua(Registry* r, const Entity e, const sol::optional<sol::object>& data,
                                const sol::this_state s) {
    using B = LuaBinding<T>;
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
  }

  template <typename T>
  static void BindRegistryAccessors(sol::table& reg, Registry* r) {
    using B = LuaBinding<T>;
    using octarine::lua_schema::LuaSchemaRegistry;
#ifndef OCTARINE_SHIPPED
    octarine::lua_borrow::InvalidateCachedMetatable<T>(reg.lua_state(), B::kLuaKey);
#endif
    const std::string key(B::kLuaKey);
    const std::string utName(B::kUsertypeName);
    const std::string optUtName = utName + "?";
    LuaSchemaRegistry::SetFunction(reg, "registry", "has_" + key,
                                   [r](const Entity e) -> bool { return r != nullptr && r->HasComponent<T>(e); });
#ifndef OCTARINE_SHIPPED
    LuaSchemaRegistry::SetFunction(
        reg, "registry", "get_" + key,
        [r](const Entity e) -> octarine::lua_borrow::BorrowedPtr<T> {
          T& comp = r->GetComponent<T>(e);
          return {r, e, &comp, B::kLuaKey};
        },
        {}, utName);
    LuaSchemaRegistry::SetFunction(
        reg, "registry", "try_get_" + key,
        [r](const sol::optional<Entity> e) -> octarine::lua_borrow::BorrowedPtr<T> {
          if (r == nullptr || !e.has_value()) {
            return {};
          }
          return {r, *e, r->TryGetComponentPtr<T>(*e), B::kLuaKey};
        },
        {}, optUtName);
    LuaSchemaRegistry::SetFunction(
        reg, "registry", "add_" + key,
        [r](const Entity e, const sol::optional<sol::object>& data,
            const sol::this_state s) -> octarine::lua_borrow::BorrowedPtr<T> {
          return {r, e, AddComponentFromLua<T>(r, e, data, s), B::kLuaKey};
        },
        {}, optUtName);
#else
    LuaSchemaRegistry::SetFunction(reg, "registry", "get_" + key,
                                   [r](const Entity e) -> T& { return r->GetComponent<T>(e); });
    LuaSchemaRegistry::SetFunction(reg, "registry", "try_get_" + key, [r](const sol::optional<Entity> e) -> T* {
      return (r != nullptr && e.has_value()) ? r->TryGetComponentPtr<T>(*e) : nullptr;
    });
    LuaSchemaRegistry::SetFunction(
        reg, "registry", "add_" + key,
        [r](const Entity e, const sol::optional<sol::object>& data, const sol::this_state s) -> T* {
          return AddComponentFromLua<T>(r, e, data, s);
        });
#endif
    LuaSchemaRegistry::SetFunction(reg, "registry", "remove_" + key, [r](const sol::optional<Entity> e) -> bool {
      if (r == nullptr || !e.has_value() || !r->HasComponent<T>(*e)) {
        return false;
      }
      r->RemoveComponent<T>(*e);
      return true;
    });
  }

  static std::vector<Entry>& entries() {
    static std::vector<Entry> instance;
    return instance;
  }
};
