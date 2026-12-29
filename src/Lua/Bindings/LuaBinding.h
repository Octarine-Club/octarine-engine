#pragma once

#include <algorithm>
#include <cstdint>
#include <glm/glm.hpp>
#include <sol/sol.hpp>
#include <string>
#include <type_traits>

#include "General/Color.h"
#include "Lua/LuaSafeNumbers.h"

namespace LuaComponentHelpers {
inline glm::vec2 SafeGetVec2(const sol::table& parentTable, const std::string& key, float defaultX = 0.0f,
                             float defaultY = 0.0f) {
  glm::vec2 result(defaultX, defaultY);
  if (sol::optional<sol::table> vecTableOpt = parentTable[key]; vecTableOpt && vecTableOpt.value().valid()) {
    sol::table& vecTable = vecTableOpt.value();
    result.x = vecTable["x"].get_or(defaultX);
    result.y = vecTable["y"].get_or(defaultY);
  }
  return result;
}

inline octarine::Color SafeGetColor(const sol::table& parentTable, const std::string& key, std::uint8_t defaultR = 0,
                                    std::uint8_t defaultG = 0, std::uint8_t defaultB = 0, std::uint8_t defaultA = 0) {
  octarine::Color result{defaultR, defaultG, defaultB, defaultA};
  if (sol::optional<sol::table> vecTableOpt = parentTable[key]; vecTableOpt && vecTableOpt.value().valid()) {
    sol::table& vecTable = vecTableOpt.value();
    auto readChannel = [&](const char* ch, const std::uint8_t fallback) -> std::uint8_t {
      const auto iv = octarine::lua_safe::ReadOptIntegral<int>(vecTable, ch);
      return iv.has_value() ? static_cast<std::uint8_t>(std::clamp(*iv, 0, 255)) : fallback;
    };
    result.r = readChannel("r", defaultR);
    result.g = readChannel("g", defaultG);
    result.b = readChannel("b", defaultB);
    result.a = readChannel("a", defaultA);
  }
  return result;
}

template <typename T>
T SafeGetOptionalValue(const sol::table& dataTable, const std::string& key, const T& defaultValue) {
  if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool>) {
    return octarine::lua_safe::ReadIntegralOr<T>(dataTable, key.c_str(), defaultValue);
  } else {
    return dataTable[key].template get_or<T>(defaultValue);
  }
}

inline sol::protected_function SafeGetProtectedFunction(const sol::table& dataTable, const std::string& key) {
  return dataTable[key].get_or(sol::protected_function(sol::lua_nil));
}

inline sol::optional<sol::table> SafeGetOptionalTable(const sol::table& dataTable, const std::string& key) {
  if (dataTable[key].is<sol::table>()) {
    return dataTable[key].get<sol::table>();
  }
  return sol::nullopt;
}
}  // namespace LuaComponentHelpers

// Specialize for each component to expose it to Lua. Each specialization MUST provide:
//   static constexpr const char* kLuaKey;          // entity-table key, e.g. "health"
//   static constexpr const char* kUsertypeName;    // sol2 usertype name, e.g. "health_component"
//   static T fromLua(const sol::object& data);     // sol::object (not table) so bare-string/int edge cases fit
//   static void bindUsertype(sol::state& lua);     // call lua.new_usertype<T>(kUsertypeName, ...);
//
// bindUsertype may include both fields and member functions in the new_usertype call,
// e.g.  "damage", &HealthComponent::Damage  alongside  "max_health", &T::max_health.
//
// Component-method hard rule: a component method may read/write the component's own fields
// ONLY. No Registry&, no EventBus*, no cross-entity reads/writes, no archetype mutation, no
// allocation, no event emission. Anything crossing those lines belongs in a system. The
// moment a method needs side effects beyond its own fields, move it out.
//
// For derived read-only state (IsDead, Fraction), bind with sol::property so scripts get
// field-style access:  "is_dead", sol::property(&T::IsDead).
// For fields with invariants (current_health clamped to [0, max_health]), bind with
// sol::property + a clamping setter so Lua can't bypass via direct field assignment.
template <typename T>
struct LuaBinding;
