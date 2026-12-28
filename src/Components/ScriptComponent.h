#pragma once

#include <sol/sol.hpp>
#include <string>
#include <utility>

#include "ECS/Entity.h"

struct ScriptComponent {
  sol::table script_table;
  sol::protected_function updateFunction;
  sol::protected_function fixedUpdateFunction;
  sol::protected_function frameUpdateFunction;
  sol::protected_function onDebugGUIFunction;
  sol::protected_function onCollisionFunction;
  sol::protected_function onCollisionExitFunction;
  sol::protected_function onDestroyFunction;
  // Absolute path of the script file this component was loaded from, when the author opted into
  // the file-backed form (`script = { source = "scripts/foo.lua" }`). Empty for inline tables -
  // those are not eligible for hot reload.
  std::string sourcePath;

  Entity cachedEntity{kInvalidEntityID};
  sol::object cachedEntityObj{sol::lua_nil};

  [[nodiscard]] sol::object GetOrCacheEntity(lua_State* L, const Entity entity) {
    if (cachedEntity == entity && cachedEntityObj.valid() && cachedEntityObj != sol::lua_nil) {
      return cachedEntityObj;
    }
    cachedEntity = entity;
    if (L != nullptr) {
      cachedEntityObj = sol::make_object(L, entity);
    }
    return cachedEntityObj;
  }

  explicit ScriptComponent(sol::table t_scriptTable = sol::lua_nil,
                           sol::protected_function t_updateFunction = sol::lua_nil,
                           sol::protected_function t_onDebugGUIFunction = sol::lua_nil,
                           sol::protected_function t_onCollisionFunction = sol::lua_nil,
                           sol::protected_function t_onCollisionExitFunction = sol::lua_nil,
                           std::string t_sourcePath = {}, sol::protected_function t_fixedUpdateFunction = sol::lua_nil,
                           sol::protected_function t_frameUpdateFunction = sol::lua_nil,
                           sol::protected_function t_onDestroyFunction = sol::lua_nil)
      : script_table(std::move(t_scriptTable)),
        updateFunction(std::move(t_updateFunction)),
        fixedUpdateFunction(std::move(t_fixedUpdateFunction)),
        frameUpdateFunction(std::move(t_frameUpdateFunction)),
        onDebugGUIFunction(std::move(t_onDebugGUIFunction)),
        onCollisionFunction(std::move(t_onCollisionFunction)),
        onCollisionExitFunction(std::move(t_onCollisionExitFunction)),
        onDestroyFunction(std::move(t_onDestroyFunction)),
        sourcePath(std::move(t_sourcePath)) {}
};
