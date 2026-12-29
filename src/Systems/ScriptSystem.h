#pragma once

#include <cstdint>
#include <glm/glm.hpp>
#include <sol/sol.hpp>

#include "Components/ScriptComponent.h"
#include "General/Color.h"
#include "General/Logger.h"
#include "Lua/Bindings/LuaComponentRegistry.h"

#ifdef OCTARINE_PROFILING
#include <string_view>

#include "Components/NameComponent.h"
#include "ECS/Registry.h"
#include "General/LuaProfiler.h"
#endif

#ifdef OCTARINE_WITH_IMGUI
#include "sol_ImGui.h"
#endif

#ifdef OCTARINE_PROFILING
namespace octarine::detail {
[[nodiscard]] inline octarine::LuaProfiler::ScopedScriptCallback MakeScriptProfileScope(
    const ContextFacade& context, const ScriptComponent& script, const std::string_view callbackKind) noexcept {
  if (!octarine::LuaProfiler::IsActive()) {
    return {};
  }
  std::string_view label;
  if (const auto* registry = context.GetRegistry(); registry != nullptr) {
    if (const auto* nameComp = registry->TryGetComponentPtr<NameComponent>(context.GetEntity());
        nameComp != nullptr && !nameComp->name.empty()) {
      label = nameComp->name;
    }
  }
  if (label.empty() && !script.sourcePath.empty()) {
    label = script.sourcePath;
  }
  return {label, context.GetEntity().GetId(), callbackKind};
}
}  // namespace octarine::detail
#endif

class ScriptSystem {
 public:
  ScriptSystem() = default;

  void CreateLuaBindings(sol::state& lua) {
    CreateLuaTypes(lua);

#ifdef OCTARINE_WITH_IMGUI
    sol_ImGui::Init(lua);
#endif
  }

  void operator()(const ContextFacade& context, ScriptComponent& script) const {
    const bool hasFixed = (script.fixedUpdateFunction != sol::lua_nil);
    const sol::protected_function& callback = hasFixed ? script.fixedUpdateFunction : script.updateFunction;
    if (callback == sol::lua_nil) {
      return;
    }

#ifdef OCTARINE_PROFILING
    const auto profScope =
        octarine::detail::MakeScriptProfileScope(context, script, hasFixed ? "fixed_update" : "update");
#endif
    sol::object entityObj = script.GetOrCacheEntity(callback.lua_state(), context.GetEntity());
    if (auto result = callback(script.script_table, entityObj, context.GetDeltaTime()); !result.valid()) {
      const sol::error err = result;
      Logger::ErrorLua(std::string(err.what()));
    }
  }

 private:
  void CreateLuaTypes(sol::state& lua) {
    // Primitives — not components; kept inline.
    lua.new_usertype<Entity>("entity", "get_id", &Entity::GetId);
    lua.new_usertype<glm::vec2>(
        "vec2", sol::constructors<glm::vec2(float, float), glm::vec2()>(), "x",
        sol::property([](const glm::vec2& v) { return v.x; }, [](glm::vec2& v, float f) { v.x = f; }), "y",
        sol::property([](const glm::vec2& v) { return v.y; }, [](glm::vec2& v, float f) { v.y = f; }));

    lua.new_usertype<octarine::Color>(
        "color",
        sol::constructors<octarine::Color(), octarine::Color(std::uint8_t, std::uint8_t, std::uint8_t, std::uint8_t)>(),
        "r",
        sol::property([](const octarine::Color& c) { return c.r; },
                      [](octarine::Color& c, std::uint8_t v) { c.r = v; }),
        "g",
        sol::property([](const octarine::Color& c) { return c.g; },
                      [](octarine::Color& c, std::uint8_t v) { c.g = v; }),
        "b",
        sol::property([](const octarine::Color& c) { return c.b; },
                      [](octarine::Color& c, std::uint8_t v) { c.b = v; }),
        "a",
        sol::property([](const octarine::Color& c) { return c.a; },
                      [](octarine::Color& c, std::uint8_t v) { c.a = v; }));

    // Component usertypes - driven by LuaComponentRegistry. Add a new component by
    // dropping a LuaBinding<T> header + one line in RegisterAllBindings.cpp.
    for (const auto& entry : LuaComponentRegistry::all()) {
      entry.bindUsertype(lua);
    }
  }
};

// Presentation-phase counterpart to ScriptSystem: runs optional `on_frame_update(self, entity, frameDt)`
// once per rendered frame (including 0-step frames and when timeScale == 0.0).
class ScriptPresentationSystem {
 public:
  ScriptPresentationSystem() = default;

  void operator()(const ContextFacade& context, ScriptComponent& script) const {
    if (script.frameUpdateFunction == sol::lua_nil) {
      return;
    }

#ifdef OCTARINE_PROFILING
    const auto profScope = octarine::detail::MakeScriptProfileScope(context, script, "frame_update");
#endif
    sol::object entityObj = script.GetOrCacheEntity(script.frameUpdateFunction.lua_state(), context.GetEntity());
    if (auto result = script.frameUpdateFunction(script.script_table, entityObj, context.GetDeltaTime());
        !result.valid()) {
      const sol::error err = result;
      Logger::ErrorLua(std::string(err.what()));
    }
  }
};
